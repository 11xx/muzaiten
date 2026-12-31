#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <vector>

namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;
using muzaiten::native::Json;

namespace {

std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string envStr(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

// Multi-chord progression over 12s so Chromaprint chroma frames vary strongly over time.
std::string melodyExprA()
{
    return "aevalsrc='0.3*(between(t,0,3)*sin(2*PI*261.63*t)+between(t,3,6)*sin(2*PI*293.66*t)+between(t,6,9)*sin(2*PI*220.00*t)+between(t,9,12)*sin(2*PI*196.00*t))"
           "+0.25*(between(t,0,3)*sin(2*PI*329.63*t)+between(t,3,6)*sin(2*PI*369.99*t)+between(t,6,9)*sin(2*PI*261.63*t)+between(t,9,12)*sin(2*PI*246.94*t))"
           "+0.2*(between(t,0,3)*sin(2*PI*392.00*t)+between(t,3,6)*sin(2*PI*440.00*t)+between(t,6,9)*sin(2*PI*329.63*t)+between(t,9,12)*sin(2*PI*293.66*t))"
           "+0.12*sin(2*PI*523.25*t+2.0*sin(2*PI*1.5*t))':s=48000:d=12";
}

std::string melodyExprB()
{
    return "aevalsrc='0.3*(between(t,0,3)*sin(2*PI*311.13*t)+between(t,3,6)*sin(2*PI*233.08*t)+between(t,6,9)*sin(2*PI*349.23*t)+between(t,9,12)*sin(2*PI*277.18*t))"
           "+0.25*(between(t,0,3)*sin(2*PI*392.00*t)+between(t,3,6)*sin(2*PI*293.66*t)+between(t,6,9)*sin(2*PI*440.00*t)+between(t,9,12)*sin(2*PI*349.23*t))"
           "+0.2*(between(t,0,3)*sin(2*PI*466.16*t)+between(t,3,6)*sin(2*PI*349.23*t)+between(t,6,9)*sin(2*PI*523.25*t)+between(t,9,12)*sin(2*PI*415.30*t))"
           "+0.14*sin(2*PI*622.25*t+1.5*sin(2*PI*3.0*t))':s=48000:d=12";
}

bool renderAudio(const std::string &expr, const std::filesystem::path &path, const std::vector<std::string> &codecArgs,
    std::string_view title, std::string_view artist, std::string_view album,
    std::string_view mbid = {}, std::string_view trimSeconds = {})
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::vector<std::string> args{"-y", "-v", "error", "-f", "lavfi", "-i", expr};
    if (!trimSeconds.empty()) {
        args.emplace_back("-t");
        args.emplace_back(trimSeconds);
    }
    args.emplace_back("-ac");
    args.emplace_back("2");
    args.emplace_back("-threads");
    args.emplace_back("1");
    for (const auto &ca : codecArgs) {
        args.push_back(ca);
    }
    args.push_back(path.string());

    const auto res = nt::runProcess("ffmpeg", std::move(args), 30000);
    if (!res.ok()) {
        std::fprintf(stderr, "ffmpeg failed: %s\n", res.stderrData.c_str());
        return false;
    }

    TagLib::FileRef ref(path.c_str(), false);
    if (ref.isNull() || !ref.file()) {
        return false;
    }
    TagLib::PropertyMap props;
    if (!title.empty()) {
        props.insert("TITLE", TagLib::String(std::string(title), TagLib::String::UTF8));
    }
    if (!artist.empty()) {
        props.insert("ARTIST", TagLib::String(std::string(artist), TagLib::String::UTF8));
        props.insert("ALBUMARTIST", TagLib::String(std::string(artist), TagLib::String::UTF8));
    }
    if (!album.empty()) {
        props.insert("ALBUM", TagLib::String(std::string(album), TagLib::String::UTF8));
    }
    props.insert("TRACKNUMBER", TagLib::String("1"));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!mbid.empty()) {
        props.insert("MUSICBRAINZ_TRACKID", TagLib::String(std::string(mbid), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    std::error_code ec;
    std::filesystem::create_directories(profile.data, ec);
    std::filesystem::create_directories(profile.state, ec);
    std::filesystem::create_directories(profile.cache, ec);
    std::filesystem::create_directories(profile.config, ec);
    ::chmod(profile.data.c_str(), 0700);
    ::chmod(profile.state.c_str(), 0700);
    ::chmod(profile.cache.c_str(), 0700);
    ::chmod(profile.config.c_str(), 0700);
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) {
        return false;
    }
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!nt::waitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) {
        return false;
    }
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return nt::waitFor([&] { return stopped; }, 10000);
}

std::string coreDbFile(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    return profile.data + "/generations/" + generation.text() + "/core.sqlite";
}

ScanRoot makeScanRoot(const std::filesystem::path &path)
{
    ScanRoot root;
    root.path = path.string();
    root.name = path.filename().string();
    root.scanEnabled = true;
    root.libraryEnabled = true;
    return root;
}

bool awaitScan(nt::RuntimeFixture &fixture, const std::filesystem::path &root)
{
    bool finished = false;
    bool succeeded = false;
    auto conn = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.background) {
            return;
        }
        finished = true;
        succeeded = outcome.error.empty() && !outcome.canceled;
    });
    fixture.core().scanService()->startScan(root.string());
    if (!nt::waitFor([&] { return finished; }, 20000) || !succeeded) {
        return false;
    }
    return nt::waitFor([&] { return fixture.core().scanService()->idle(); }, 20000);
}

domain::CoreResult<domain::CoreCommandOutcome> submitCoreCommand(nt::RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) {
        return std::unexpected(req.error());
    }
    if (!nt::waitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Timed out"});
    }
    return std::move(*out);
}

std::string sqlText(const std::string &dbPath, const char *sql, std::string_view arg = {})
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return {};
    }
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return {};
    }
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    if (!arg.empty()) {
        sqlite3_bind_text(stmt, 1, arg.data(), static_cast<int>(arg.size()), SQLITE_TRANSIENT);
    }
    if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
        return {};
    }
    return std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)),
        static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
}

int sqlInt(const std::string &dbPath, const char *sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return -1;
    }
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return -1;
    }
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        return -1;
    }
    return sqlite3_column_int(stmt, 0);
}

int runTool(const std::string &program, const std::vector<std::string> &args, std::string &out, std::string &err)
{
    const auto res = nt::runProcess(program, args, 30000);
    out = res.stdoutData;
    err = res.stderrData;
    if (res.timedOut || res.termSignal != 0 || !res.error.empty()) {
        return -1;
    }
    return res.exitCode;
}

Json parseObj(std::string_view text)
{
    const auto parsed = muzaiten::native::parseJsonObject(text);
    return parsed ? *parsed : Json::object();
}

} // namespace

class CoreLocalAudioMatchTest final {
public:
    NT_SUITE(CoreLocalAudioMatchTest)
        NT_CASE(crossCodecFlacMp3OpusAutoUnifiesAndPropagatesRatings)
        NT_CASE(conflictingMbidAndTrimmedAreCandidateOnlyAndRetractStaysSplit)
        NT_CASE(indexedChromaprintFilterUsesPrimaryKeyLookup)
    NT_END_SUITE()

    void crossCodecFlacMp3OpusAutoUnifiesAndPropagatesRatings();
    void conflictingMbidAndTrimmedAreCandidateOnlyAndRetractStaysSplit();
    void indexedChromaprintFilterUsesPrimaryKeyLookup();
};

void CoreLocalAudioMatchTest::crossCodecFlacMp3OpusAutoUnifiesAndPropagatesRatings()
{
    const std::string ctlBin = envStr("MUZAITEN_BINARY");
    const std::string conformBin = envStr("MDM_CONFORM_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY required");
    NT_VERIFY2(!conformBin.empty() && nt::fileExists(conformBin), "MDM_CONFORM_BINARY required");

    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto flacPath = root / "Album" / "journey.flac";
    const auto mp3Path = root / "Portable" / "journey.mp3";
    const auto opusPath = root / "Mobile" / "journey.opus";
    const auto distinctPath = root / "Other" / "different.flac";

    NT_VERIFY(renderAudio(melodyExprA(), flacPath, {"-c:a", "flac"},
        "Harmonic Journey", "Wave Lab", "Studio LP"));
    NT_VERIFY(renderAudio(melodyExprA(), mp3Path, {"-c:a", "libmp3lame", "-b:a", "192k"},
        "Harmonic Journey", "Wave Lab", "Portable Mix"));
    NT_VERIFY(renderAudio(melodyExprA(), opusPath, {"-c:a", "libopus", "-b:a", "128k"},
        "Harmonic Journey", "", ""));
    NT_VERIFY(renderAudio(melodyExprB(), distinctPath, {"-c:a", "flac"},
        "Other Theme", "Different Artist", "Other LP"));

    std::string recFlac;
    std::string recMp3;
    std::string recOpus;
    std::string recDistinct;
    std::string fileFlac;
    std::string playlistId;
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        NT_VERIFY(awaitScan(fixture, root));

        recFlac = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "Album/journey.flac");
        recMp3 = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "Portable/journey.mp3");
        recOpus = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "Mobile/journey.opus");
        recDistinct = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "Other/different.flac");
        fileFlac = sqlText(coreDb, R"(SELECT i.public_id FROM ops_file_placement p
            JOIN identity i ON i.rid=p.file_rid WHERE p.relative_path=?1)", "Album/journey.flac");
        NT_VERIFY(!recFlac.empty() && !recMp3.empty() && !recOpus.empty() && !recDistinct.empty());
        NT_VERIFY(recFlac != recMp3 && recFlac != recOpus && recFlac != recDistinct);

        // Seed a playlist so we can export and verify audio-match/1 + chromaprint/1 in MZT.
        auto occBody = md::object();
        md::setMember(occBody, "status", md::stringValue("resolved"));
        md::setMember(occBody, "recording", md::stringValue(recFlac));
        md::setMember(occBody, "bound_to", md::stringValue(fileFlac));
        auto display = md::object();
        md::setMember(display, "title", md::stringValue("Harmonic Journey"));
        md::setMember(display, "artist", md::stringValue("Wave Lab"));
        md::setMember(occBody, "display", std::move(display));
        domain::CreatePlaylist pl;
        pl.name = "Audio Match Export";
        pl.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occBody)});
        const auto created = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), domain::PlaylistCommand{std::move(pl)}, std::nullopt});
        NT_VERIFY2(created.has_value() && created->playlistId.has_value(),
                   created.has_value() ? "missing playlistId" : created.error().detail);
        playlistId = *created->playlistId;
        NT_VERIFY(fixture.shutdown());
    }

    std::string out;
    std::string err;
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "fingerprint", "--all"}, out, err), 0);
    const Json fpJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getBool(fpJson, "ok"), out);
    NT_COMPARE(muzaiten::native::getInt(fpJson, "admitted"), 4);
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_chromaprint_index"), 4);
    NT_VERIFY(sqlInt(coreDb, "SELECT count(*) FROM ops_chromaprint_band") > 40);

    // Sub-linear LSH candidate query finds the cross-codec peers for the FLAC file.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto lsh = store->chromaprintLshCandidates(fileFlac);
        NT_VERIFY(lsh.has_value());
        NT_VERIFY(lsh->size() >= 2);
    }

    // Run local audio match: FLAC + MP3 + Opus auto-unify via reversible same-as while distinct stays separate.
    const int matchRc = runTool(ctlBin, {"--json", "identity", "match", "--all"}, out, err);
    NT_VERIFY2(matchRc == 0, "out=" + out + " err=" + err);
    const Json matchJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getBool(matchJson, "ok"), out);
    NT_VERIFY2(muzaiten::native::getInt(matchJson, "auto_accepted") >= 2, out);
    NT_VERIFY(sqlInt(coreDb, "SELECT count(*) FROM evidence WHERE kind='audio-match/1'") >= 2);

    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto gFlac = store->canonical(domain::AliasRelation::SameAs, recFlac);
        const auto gMp3 = store->canonical(domain::AliasRelation::SameAs, recMp3);
        const auto gOpus = store->canonical(domain::AliasRelation::SameAs, recOpus);
        const auto gDist = store->canonical(domain::AliasRelation::SameAs, recDistinct);
        NT_VERIFY(gFlac.has_value() && gMp3.has_value() && gOpus.has_value() && gDist.has_value());
        NT_COMPARE(gFlac->canonical, gMp3->canonical);
        NT_COMPARE(gFlac->canonical, gOpus->canonical);
        NT_COMPARE(gFlac->members.size(), std::size_t{3});
        NT_COMPARE(gDist->members.size(), std::size_t{1});
        NT_VERIFY(gDist->canonical != gFlac->canonical);

        // All 3 matched files remain distinct individually playable sources.
        const auto sources = store->recordingSources(recFlac);
        NT_VERIFY(sources.has_value());
        NT_COMPARE(sources->size(), std::size_t{3});
    }

    // Rate the FLAC recording 90 -> MP3 & Opus personal views immediately reflect 90.
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto install = store->installation();
        NT_VERIFY(install.has_value());
        domain::EditAnnotation edit{
            install->listener, recFlac, currentEpochMs(), domain::RatingEdit{90u}};
        const auto rated = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt});
        NT_VERIFY(rated.has_value());

        const auto fresh = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(fresh.has_value());
        const std::array<std::string, 3> subjects{recFlac, recMp3, recOpus};
        const auto views = fresh->personalViews(install->listener, subjects);
        NT_VERIFY(views.has_value() && views->size() == 3);
        for (const auto &view : *views) {
            NT_COMPARE(view.active.score, std::optional<int>(90));
        }
        NT_VERIFY(fixture.shutdown());
    }

    // Export .mzt and verify mdm-conform --profile muzaiten passes cleanly.
    const std::string mztPath = state.filePathString("audio-match-export.mzt");
    const int expRc = runTool(ctlBin, {"--json", "export", "playlist", playlistId, mztPath}, out, err);
    NT_VERIFY2(expRc == 0, "out=" + out + " err=" + err);
    const int confRc = runTool(conformBin, {"--profile", "muzaiten", mztPath}, out, err);
    NT_VERIFY2(confRc == 0, "out=" + out + " err=" + err);
    const Json confJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getString(confJson, "format"), std::string("mzt"));
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(confJson, "diagnostics").size(), std::size_t{0});

    // Separating one matched pair keeps the other pair together. Matching
    // again must not reach the separated recording through the remaining pair.
    const std::string splitA = sqlText(coreDb, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.from_rid
        WHERE k.relation='same-as' AND k.state=3 ORDER BY k.k LIMIT 1)");
    const std::string splitB = sqlText(coreDb, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.to_rid
        WHERE k.relation='same-as' AND k.state=3 ORDER BY k.k LIMIT 1)");
    NT_VERIFY(!splitA.empty() && !splitB.empty());
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "retract", splitA, splitB}, out, err), 0);
    const std::string keptA = sqlText(coreDb, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.from_rid
        WHERE k.relation='same-as' AND k.state=3 ORDER BY k.k LIMIT 1)");
    const std::string keptB = sqlText(coreDb, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.to_rid
        WHERE k.relation='same-as' AND k.state=3 ORDER BY k.k LIMIT 1)");
    NT_VERIFY(!keptA.empty() && !keptB.empty());
    const int links = sqlInt(coreDb, "SELECT count(*) FROM link");
    for (int run = 0; run < 2; ++run) {
        NT_COMPARE(runTool(ctlBin, {"--json", "identity", "match", "--all"}, out, err), 0);
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto kept = store->canonical(domain::AliasRelation::SameAs, keptA);
        const auto split = store->canonical(domain::AliasRelation::SameAs, splitA);
        NT_VERIFY(kept.has_value() && split.has_value());
        NT_COMPARE(kept->members.size(), std::size_t{2});
        NT_VERIFY(std::ranges::find(kept->members, keptB) != kept->members.end());
        NT_VERIFY(std::ranges::find(split->members, splitB) == split->members.end());
        NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM link"), links);
    }
}

void CoreLocalAudioMatchTest::conflictingMbidAndTrimmedAreCandidateOnlyAndRetractStaysSplit()
{
    const std::string ctlBin = envStr("MUZAITEN_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY required");

    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto mbidA = root / "MbidA" / "track.flac";
    const auto mbidB = root / "MbidB" / "track.mp3";
    const auto trimmed = root / "Trimmed" / "short.mp3";

    // Two files with identical audio but distinct MusicBrainz Recording IDs -> candidate ONLY.
    NT_VERIFY(renderAudio(melodyExprA(), mbidA, {"-c:a", "flac"},
        "Same Melody", "Wave Lab", "Release A", "11111111-2222-4333-8444-555555555555"));
    NT_VERIFY(renderAudio(melodyExprA(), mbidB, {"-c:a", "libmp3lame", "-b:a", "192k"},
        "Same Melody", "Wave Lab", "Release B", "66666666-7777-4888-8999-aaaaaaaaaaaa"));
    // Trimmed 7s excerpt (duration diff 5s > max(3s, 2%)) -> candidate ONLY.
    NT_VERIFY(renderAudio(melodyExprA(), trimmed, {"-c:a", "libmp3lame", "-b:a", "192k"},
        "Same Melody", "Wave Lab", "Short Edit", {}, "7"));

    std::string recA;
    std::string recB;
    std::string recTrimmed;
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        NT_VERIFY(awaitScan(fixture, root));

        recA = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "MbidA/track.flac");
        recB = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "MbidB/track.mp3");
        recTrimmed = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "Trimmed/short.mp3");
        NT_VERIFY(!recA.empty() && !recB.empty() && !recTrimmed.empty());
        NT_VERIFY(fixture.shutdown());
    }

    std::string out;
    std::string err;
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "fingerprint", "--all"}, out, err), 0);
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "match", "--all"}, out, err), 0);
    const Json matchJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getBool(matchJson, "ok"), out);
    NT_COMPARE(muzaiten::native::getInt(matchJson, "auto_accepted"), 0);
    NT_VERIFY2(muzaiten::native::getInt(matchJson, "candidates") >= 2, out);

    // None of the three were auto-merged.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        NT_COMPARE(store->canonical(domain::AliasRelation::SameAs, recA)->members.size(), std::size_t{1});
        NT_COMPARE(store->canonical(domain::AliasRelation::SameAs, recB)->members.size(), std::size_t{1});
        NT_COMPARE(store->canonical(domain::AliasRelation::SameAs, recTrimmed)->members.size(), std::size_t{1});
    }

    // List candidate matches via CLI.
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "matches", "--state", "candidate"}, out, err), 0);
    const auto candArr = muzaiten::native::getArrayOrEmpty(parseObj(out), "matches");
    NT_VERIFY(candArr.size() >= 2);

    // Operator explicitly accepts (recA, recB) -> unified.
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "accept", recA, recB}, out, err), 0);
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto gA = store->canonical(domain::AliasRelation::SameAs, recA);
        const auto gB = store->canonical(domain::AliasRelation::SameAs, recB);
        NT_COMPARE(gA->canonical, gB->canonical);
        NT_COMPARE(gA->members.size(), std::size_t{2});
    }

    // Operator retracts (recA, recB) -> split permanently; subsequent identity match respects retraction.
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "retract", recA, recB}, out, err), 0);
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "match", "--all"}, out, err), 0);
    const Json rematchJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getInt(rematchJson, "auto_accepted"), 0);
    NT_VERIFY(muzaiten::native::getInt(rematchJson, "blocked") >= 1);
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        NT_COMPARE(store->canonical(domain::AliasRelation::SameAs, recA)->members.size(), std::size_t{1});
    }
}

void CoreLocalAudioMatchTest::indexedChromaprintFilterUsesPrimaryKeyLookup()
{
    nt::TempDir state;
    NT_VERIFY(state.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const std::string targetListing = md::TypeId::mint("listing").format();
    const std::string missingListing = md::TypeId::mint("listing").format();
    const std::string targetRecording = md::TypeId::mint("rec").format();
    const std::string targetEvidence = md::TypeId::mint("evid").format();

    {
        sqlite3 *db = nullptr;
        NT_COMPARE(sqlite3_open_v2(coreDb.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
        int persistWal = 1;
        sqlite3_file_control(db, "main", SQLITE_FCNTL_PERSIST_WAL, &persistWal);
        const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
        NT_COMPARE(sqlite3_exec(db, "PRAGMA foreign_keys=OFF; BEGIN IMMEDIATE;", nullptr, nullptr, nullptr), SQLITE_OK);

        sqlite3_stmt *insId = nullptr;
        sqlite3_stmt *insFp = nullptr;
        NT_COMPARE(sqlite3_prepare_v2(db, "INSERT INTO identity(rid, public_id, required_kind) VALUES (?1, ?2, ?3)",
                                      -1, &insId, nullptr), SQLITE_OK);
        NT_COMPARE(sqlite3_prepare_v2(db, "INSERT INTO ops_chromaprint_index(file_rid, evidence_rid, algorithm, duration_ms, frames, fingerprint) "
                                          "VALUES (?1, ?2, 2, 180000, 1400, ?3)", -1, &insFp, nullptr), SQLITE_OK);
        const auto finStmts = nt::makeScopeGuard([&] { sqlite3_finalize(insId); sqlite3_finalize(insFp); });

        const std::string fillerBlob(4096, '\x5A');
        for (int i = 0; i < 1500; ++i) {
            const sqlite3_int64 fileRid = 10000 + i * 2;
            const sqlite3_int64 evRid = fileRid + 1;
            const std::string fid = md::TypeId::mint("file").format();
            const std::string eid = md::TypeId::mint("evid").format();
            sqlite3_reset(insId);
            sqlite3_bind_int64(insId, 1, fileRid);
            sqlite3_bind_text(insId, 2, fid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insId, 3, "file", -1, SQLITE_STATIC);
            NT_COMPARE(sqlite3_step(insId), SQLITE_DONE);

            sqlite3_reset(insId);
            sqlite3_bind_int64(insId, 1, evRid);
            sqlite3_bind_text(insId, 2, eid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insId, 3, "evidence", -1, SQLITE_STATIC);
            NT_COMPARE(sqlite3_step(insId), SQLITE_DONE);

            sqlite3_reset(insFp);
            sqlite3_bind_int64(insFp, 1, fileRid);
            sqlite3_bind_int64(insFp, 2, evRid);
            sqlite3_bind_blob(insFp, 3, fillerBlob.data(), static_cast<int>(fillerBlob.size()), SQLITE_STATIC);
            NT_COMPARE(sqlite3_step(insFp), SQLITE_DONE);
        }

        // Insert one listing linked to a recording with an indexed chromaprint, and one unindexed listing.
        const sqlite3_int64 listRid = 50000;
        const sqlite3_int64 recRid = 50001;
        const sqlite3_int64 evRid = 50002;
        const sqlite3_int64 missRid = 50003;
        auto addId = [&](sqlite3_int64 rid, const std::string &pub, const char *kind) {
            sqlite3_reset(insId);
            sqlite3_bind_int64(insId, 1, rid);
            sqlite3_bind_text(insId, 2, pub.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(insId, 3, kind, -1, SQLITE_STATIC);
            NT_COMPARE(sqlite3_step(insId), SQLITE_DONE);
        };
        addId(listRid, targetListing, "listing");
        addId(recRid, targetRecording, "recording");
        addId(evRid, targetEvidence, "evidence");
        addId(missRid, missingListing, "listing");

        const std::string targetBlob("target-fp-payload");
        sqlite3_reset(insFp);
        sqlite3_bind_int64(insFp, 1, listRid);
        sqlite3_bind_int64(insFp, 2, evRid);
        sqlite3_bind_blob(insFp, 3, targetBlob.data(), static_cast<int>(targetBlob.size()), SQLITE_STATIC);
        NT_COMPARE(sqlite3_step(insFp), SQLITE_DONE);

        NT_COMPARE(sqlite3_exec(db, "INSERT INTO link_key(k, from_rid, relation, to_term, to_rid, state) VALUES (50004, 50000, 'listing-of', 'rec', 50001, 3);",
                                nullptr, nullptr, nullptr), SQLITE_OK);
        NT_COMPARE(sqlite3_exec(db, "COMMIT; PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr), SQLITE_OK);
    }
    ::chmod(coreDb.c_str(), 0600);
    ::chmod((coreDb + "-wal").c_str(), 0600);
    ::chmod((coreDb + "-shm").c_str(), 0600);

    const auto store = domain::CoreStore::open(pair->corePath());
    NT_VERIFY2(store.has_value(), store ? "" : store.error().detail);

    const auto filtered = store->indexedChromaprints(targetListing);
    NT_VERIFY(filtered.has_value());
    NT_COMPARE(filtered->size(), std::size_t{1});
    NT_COMPARE(filtered->front().fileId, targetListing);
    NT_COMPARE(filtered->front().recordingId, targetRecording);
    NT_COMPARE(filtered->front().evidenceId, targetEvidence);

    const auto missingFiltered = store->indexedChromaprints(missingListing);
    NT_VERIFY(missingFiltered.has_value());
    NT_VERIFY(missingFiltered->empty());

    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) {
        const auto present = store->hasIndexedChromaprint(targetListing);
        NT_VERIFY(present.has_value() && *present);
        const auto absent = store->hasIndexedChromaprint(missingListing);
        NT_VERIFY(absent.has_value() && !*absent);
    }
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    NT_VERIFY2(elapsedMs < 200, "PK chromaprint probes took " + std::to_string(elapsedMs) + " ms");
}

NT_MAIN(CoreLocalAudioMatchTest)
