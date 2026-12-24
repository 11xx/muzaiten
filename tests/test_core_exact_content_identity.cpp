#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalFileBinding.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace domain = muzaiten::domain;
namespace binding = muzaiten::domain::binding;
namespace md = muzaiten::musicdata;

namespace {

std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void appendLe16(std::string &out, std::uint16_t v)
{
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8u) & 0xffu));
}

void appendLe32(std::string &out, std::uint32_t v)
{
    out.push_back(static_cast<char>(v & 0xffu));
    out.push_back(static_cast<char>((v >> 8u) & 0xffu));
    out.push_back(static_cast<char>((v >> 16u) & 0xffu));
    out.push_back(static_cast<char>((v >> 24u) & 0xffu));
}

bool writeSineFlac(const std::filesystem::path &path, int freqHz, std::string_view title, std::string_view artist,
    std::string_view album, std::string_view trackNumber, std::string_view date = {})
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    const auto res = nt::runProcess("ffmpeg", {
        "-y", "-v", "error", "-f", "lavfi",
        "-i", "sine=frequency=" + std::to_string(freqHz) + ":sample_rate=44100:duration=0.4",
        "-ac", "2", "-threads", "1", "-c:a", "flac", path.string(),
    }, 15000);
    if (!res.ok()) {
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
    if (!trackNumber.empty()) {
        props.insert("TRACKNUMBER", TagLib::String(std::string(trackNumber), TagLib::String::UTF8));
    }
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!date.empty()) {
        props.insert("DATE", TagLib::String(std::string(date), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

bool writeSilentWav(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    constexpr std::uint32_t rate = 44100;
    constexpr std::uint32_t bytes = rate * 4 / 2;
    std::string buf;
    buf.reserve(44 + bytes);
    buf.append("RIFF", 4);
    appendLe32(buf, 36 + bytes);
    buf.append("WAVEfmt ", 8);
    appendLe32(buf, 16);
    appendLe16(buf, 1);
    appendLe16(buf, 2);
    appendLe32(buf, rate);
    appendLe32(buf, rate * 4);
    appendLe16(buf, 4);
    appendLe16(buf, 16);
    buf.append("data", 4);
    appendLe32(buf, bytes);
    buf.append(bytes, '\0');
    return nt::writeFile(path, buf);
}

bool writeFlacWithZeroMd5(const std::filesystem::path &srcPath, const std::filesystem::path &dstPath)
{
    auto bytesOpt = nt::readFile(srcPath);
    if (!bytesOpt || bytesOpt->size() < 42 || bytesOpt->substr(0, 4) != "fLaC") {
        return false;
    }
    for (std::size_t i = 26; i < 42; ++i) {
        (*bytesOpt)[i] = '\0';
    }
    std::error_code ec;
    std::filesystem::create_directories(dstPath.parent_path(), ec);
    if (ec) {
        return false;
    }
    return nt::writeFile(dstPath, *bytesOpt);
}

bool writeLargeFlacOver32MiB(const std::filesystem::path &dstPath, std::string_view title, std::string_view artist,
    std::string_view album, std::string_view trackNumber, std::string_view date)
{
    std::error_code ec;
    std::filesystem::create_directories(dstPath.parent_path(), ec);
    if (ec) {
        return false;
    }
    const auto res = nt::runProcess("ffmpeg", {
        "-y", "-v", "error",
        "-f", "lavfi", "-i", "anoisesrc=r=96000:d=100:s=1",
        "-f", "lavfi", "-i", "anoisesrc=r=96000:d=100:s=2",
        "-filter_complex", "amerge=inputs=2", "-ac", "2",
        "-threads", "1", "-c:a", "flac", "-compression_level", "0", dstPath.string(),
    }, 30000);
    if (!res.ok()) {
        return false;
    }
    TagLib::FileRef ref(dstPath.c_str(), false);
    if (ref.isNull() || !ref.file()) {
        return false;
    }
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(std::string(title), TagLib::String::UTF8));
    props.insert("ARTIST", TagLib::String(std::string(artist), TagLib::String::UTF8));
    props.insert("ALBUMARTIST", TagLib::String(std::string(artist), TagLib::String::UTF8));
    props.insert("ALBUM", TagLib::String(std::string(album), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String(std::string(trackNumber), TagLib::String::UTF8));
    props.insert("DISCNUMBER", TagLib::String("1"));
    props.insert("DATE", TagLib::String(std::string(date), TagLib::String::UTF8));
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

bool submitCoreCommand(nt::RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) {
        std::fprintf(stderr, "submit rejected: %s\n", req.error().detail.c_str());
        return false;
    }
    if (!nt::waitFor([&] { return out.has_value(); }, 10000)) {
        return false;
    }
    if (!out->has_value()) {
        std::fprintf(stderr, "command failed: %s\n", out->error().detail.c_str());
        return false;
    }
    return true;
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

int sqlInt(const std::string &dbPath, const char *sql, std::string_view arg = {})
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
    if (!arg.empty()) {
        sqlite3_bind_text(stmt, 1, arg.data(), static_cast<int>(arg.size()), SQLITE_TRANSIENT);
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        return -1;
    }
    return sqlite3_column_int(stmt, 0);
}

} // namespace

class CoreExactContentIdentityTest final {
public:
    NT_SUITE(CoreExactContentIdentityTest)
        NT_CASE(flacStreamInfoMd5ParserAndZeroGuard)
        NT_CASE(largeFlacMoveAbove32MiB)
        NT_CASE(duplicateLosslessCopiesAutoUnifyAndRetract)
        NT_CASE(zeroMd5AndSilenceDoNotMerge)
    NT_END_SUITE()

    void flacStreamInfoMd5ParserAndZeroGuard();
    void largeFlacMoveAbove32MiB();
    void duplicateLosslessCopiesAutoUnifyAndRetract();
    void zeroMd5AndSilenceDoNotMerge();
};

void CoreExactContentIdentityTest::flacStreamInfoMd5ParserAndZeroGuard()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    const auto flac = temp.filePath("tone.flac");
    NT_VERIFY(writeSineFlac(flac, 440, "Tone", "Artist", "Album", "1"));

    const auto readProof = [](const std::filesystem::path &path) -> std::optional<binding::ContentMatch> {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return {};
        }
        const auto closeFd = nt::makeScopeGuard([&] { ::close(fd); });
        struct stat st {};
        if (::fstat(fd, &st) != 0) {
            return {};
        }
        return binding::FileContentProof::readFlacStreamInfoMd5(fd, static_cast<std::uint64_t>(st.st_size));
    };

    const auto match = readProof(flac);
    NT_VERIFY(match.has_value());
    NT_COMPARE(match->basis, binding::ContentBasis::FlacStreamInfoMd5);
    NT_COMPARE(match->sha256.size(), std::size_t{32});
    NT_COMPARE(match->sampleRate, std::uint32_t{44100});
    NT_COMPARE(match->channels, std::uint16_t{2});
    NT_COMPARE(match->bitDepth, std::uint16_t{16});
    NT_VERIFY(match->frames > 0);
    NT_VERIFY(!binding::FileContentProof::isZeroMd5(match->sha256, match->frames * match->channels * 2));

    // Leading ID3v2 header must be skipped transparently.
    const auto id3Flac = temp.filePath("id3-prefixed.flac");
    {
        const auto payload = nt::readFile(flac);
        NT_VERIFY(payload.has_value());
        std::string id3(20, '\0');
        id3[0] = 'I';
        id3[1] = 'D';
        id3[2] = '3';
        id3[3] = 3;
        id3[9] = 10;
        id3.append(*payload);
        NT_VERIFY(nt::writeFile(id3Flac, id3));
    }
    const auto id3Match = readProof(id3Flac);
    NT_VERIFY(id3Match.has_value());
    NT_VERIFY(*id3Match == *match);

    // Zeroed MD5 must be rejected.
    const auto zeroMd5 = temp.filePath("zero-md5.flac");
    NT_VERIFY(writeFlacWithZeroMd5(flac, zeroMd5));
    NT_VERIFY(!readProof(zeroMd5).has_value());

    // Silent WAV guard detects digital silence accurately.
    const auto silent = temp.filePath("silent.wav");
    NT_VERIFY(writeSilentWav(silent));
    NT_VERIFY(binding::FileContentProof::isSilentWaveFile(silent.string()));
    NT_VERIFY(!binding::FileContentProof::isSilentWaveFile(flac.string()));
}

void CoreExactContentIdentityTest::largeFlacMoveAbove32MiB()
{
    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", state.pathString());

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    NT_VERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto original = root / "Original" / "hi-res.flac";
    NT_VERIFY(writeLargeFlacOver32MiB(original, "HiRes Track", "Big Band", "HiRes LP", "1", "2025"));
    NT_VERIFY(nt::fileSize(original).value_or(0) > binding::maxLocalBindingBytes);

    nt::RuntimeFixture fixture;
    NT_VERIFY(fixture.start({}, 10000, &generation));
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    NT_VERIFY(awaitScan(fixture, root));

    // >32 MiB FLAC has whole IS NULL but ops_binding_audio_proof populated with flac-streaminfo-md5.
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_content WHERE whole IS NULL"), 1);
    NT_COMPARE(sqlText(coreDb, "SELECT audio_basis FROM ops_binding_audio_proof"), std::string("flac-streaminfo-md5"));
    const std::string recBefore = sqlText(coreDb, "SELECT recording FROM ops_file_capture");
    NT_VERIFY(!recBefore.empty());

    // Rate the recording 80/100 before moving the >32 MiB FLAC.
    {
        auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto install = store->installation();
        NT_VERIFY(install.has_value());
        domain::EditAnnotation edit{
            install->listener, recBefore, currentEpochMs(), domain::RatingEdit{80u}};
        NT_VERIFY(submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt}));
    }

    // Move the >32 MiB FLAC to a new directory and rescan.
    const auto moved = root / "Moved" / "hi-res-renamed.flac";
    std::error_code ec;
    std::filesystem::create_directories(moved.parent_path(), ec);
    NT_VERIFY(!ec);
    std::filesystem::rename(original, moved, ec);
    NT_VERIFY(!ec);
    NT_VERIFY(awaitScan(fixture, root));

    // Verify local-move/1 bound the moved file to the original recording and rating survived.
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_source WHERE rule='org.muzaiten.local-move/1' AND target=?1", recBefore), 1);
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto install = store->installation();
        NT_VERIFY(install.has_value());
        const std::array<std::string, 1> subjects{recBefore};
        const auto views = store->personalViews(install->listener, subjects);
        NT_VERIFY(views.has_value() && !views->empty() && views->front().active.score == 80);
    }

    NT_VERIFY(fixture.shutdown());
}

void CoreExactContentIdentityTest::duplicateLosslessCopiesAutoUnifyAndRetract()
{
    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", state.pathString());

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    NT_VERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto copyA = root / "Album" / "01.flac";
    const auto copyB = root / "Compilation" / "05.flac";
    const auto conflictTitle = root / "Other" / "09.flac";
    NT_VERIFY(writeSineFlac(copyA, 659, "Shared Song", "The Artist", "Studio Album", "1", "2024"));
    std::error_code ec;
    std::filesystem::create_directories(copyB.parent_path(), ec);
    NT_VERIFY(!ec);
    NT_VERIFY(nt::copyFile(copyA, copyB));
    // Retag copyB so whole-file SHA-256 differs (different album/track) while FLAC STREAMINFO MD5 matches.
    {
        TagLib::FileRef ref(copyB.c_str(), false);
        NT_VERIFY(!ref.isNull() && ref.file() != nullptr);
        auto props = ref.file()->properties();
        props.replace("ALBUM", TagLib::String("Greatest Hits"));
        props.replace("TRACKNUMBER", TagLib::String("5"));
        NT_VERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }
    // Same audio bytes, conflicting TITLE -> must NOT auto-merge.
    std::filesystem::create_directories(conflictTitle.parent_path(), ec);
    NT_VERIFY(!ec);
    NT_VERIFY(nt::copyFile(copyA, conflictTitle));
    {
        TagLib::FileRef ref(conflictTitle.c_str(), false);
        NT_VERIFY(!ref.isNull() && ref.file() != nullptr);
        auto props = ref.file()->properties();
        props.replace("TITLE", TagLib::String("Different Track Name"));
        NT_VERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }

    nt::RuntimeFixture fixture;
    NT_VERIFY(fixture.start({}, 10000, &generation));
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    NT_VERIFY(awaitScan(fixture, root));

    const std::string recA = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
        JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path='Album/01.flac')");
    const std::string recB = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
        JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path='Compilation/05.flac')");
    const std::string recConflict = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
        JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path='Other/09.flac')");
    NT_VERIFY(!recA.empty() && !recB.empty() && !recConflict.empty());
    NT_VERIFY(recA != recB && recA != recConflict);

    // copyA and copyB automatically unified via reversible org.muzaiten.local-content-match/1 same-as link.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto groupA = store->canonical(domain::AliasRelation::SameAs, recA);
        const auto groupB = store->canonical(domain::AliasRelation::SameAs, recB);
        const auto groupC = store->canonical(domain::AliasRelation::SameAs, recConflict);
        NT_VERIFY(groupA.has_value() && groupB.has_value() && groupC.has_value());
        NT_COMPARE(groupA->canonical, groupB->canonical);
        NT_COMPARE(groupA->members.size(), std::size_t{2});
        NT_COMPARE(groupC->members.size(), std::size_t{1});
        NT_VERIFY(groupC->canonical != groupA->canonical);
    }
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_revision WHERE rule='org.muzaiten.local-content-match/1'"), 1);

    // Rating copyA immediately applies to copyB's personal view, while both files remain distinct playable placements.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto install = store->installation();
        NT_VERIFY(install.has_value());
        domain::EditAnnotation edit{
            install->listener, recA, currentEpochMs(), domain::RatingEdit{90u}};
        NT_VERIFY(submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt}));

        const auto freshStore = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(freshStore.has_value());
        const std::array<std::string, 2> subjects{recA, recB};
        const auto views = freshStore->personalViews(install->listener, subjects);
        NT_VERIFY(views.has_value() && views->size() == 2);
        NT_COMPARE(views->at(0).active.score, std::optional<int>(90));
        NT_COMPARE(views->at(1).active.score, std::optional<int>(90));
    }
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_file_placement WHERE present=1"), 3);

    // Human retraction permanently splits the pair and subsequent scans do not re-link it.
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto install = store->installation();
        NT_VERIFY(install.has_value());
        const auto [first, second] = std::minmax(recA, recB);
        const domain::LinkKey key{first, "same-as", domain::EntityTarget{second}};
        const auto heads = store->linkHeads(key);
        NT_VERIFY(heads.has_value() && heads->state == domain::LinkState::Accepted && !heads->heads.ids.empty());
        auto body = md::object();
        md::setMember(body, "id", md::stringValue(md::TypeId::mint("link").format()));
        md::setMember(body, "origin", md::stringValue(install->writerOrigin));
        md::setMember(body, "from", md::stringValue(first));
        md::setMember(body, "relation", md::stringValue("same-as"));
        md::setMember(body, "to", md::stringValue(second));
        md::setMember(body, "state", md::stringValue("retracted"));
        md::setMember(body, "at", md::Value{static_cast<std::uint64_t>(currentEpochMs())});
        md::Value::Array parents;
        for (const auto &pid : heads->heads.ids) {
            parents.push_back(md::stringValue(pid));
        }
        md::setMember(body, "supersedes", md::Value{std::move(parents)});
        const auto raw = md::encodeRecord(body);
        domain::AdmitCatalogue batch;
        batch.carrier = md::Carrier::Mlb;
        batch.origin = install->writerOrigin;
        batch.records.push_back({md::RecordKind::Link, raw});
        NT_VERIFY(submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("link").format(), std::move(batch), std::nullopt}));
    }
    NT_VERIFY(awaitScan(fixture, root));
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto groupA = store->canonical(domain::AliasRelation::SameAs, recA);
        NT_VERIFY(groupA.has_value());
        NT_COMPARE(groupA->members.size(), std::size_t{1});
    }

    NT_VERIFY(fixture.shutdown());
}

void CoreExactContentIdentityTest::zeroMd5AndSilenceDoNotMerge()
{
    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", state.pathString());

    const auto stores = StoreGeneration::select();
    const auto generation = domain::GenerationId::mint();
    NT_VERIFY(initializePair(stores.profile(), generation));
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto base = media.filePath("base.flac");
    NT_VERIFY(writeSineFlac(base, 784, "Same", "Band", "LP", "1"));
    const auto zeroA = root / "ZeroA" / "01.flac";
    const auto zeroB = root / "ZeroB" / "01.flac";
    NT_VERIFY(writeFlacWithZeroMd5(base, zeroA));
    NT_VERIFY(writeFlacWithZeroMd5(base, zeroB));
    // Change album on zeroB so whole-file SHA-256 differs; zero MD5 must NOT match as audio proof.
    {
        TagLib::FileRef ref(zeroB.c_str(), false);
        NT_VERIFY(!ref.isNull() && ref.file() != nullptr);
        auto props = ref.file()->properties();
        props.replace("ALBUM", TagLib::String("LP 2"));
        NT_VERIFY(ref.file()->setProperties(props).isEmpty() && ref.file()->save());
    }
    // Two identical pure-silence WAVs must NOT merge even though whole-file SHA-256 matches.
    NT_VERIFY(writeSilentWav(root / "Silence" / "01.wav"));
    NT_VERIFY(writeSilentWav(root / "Silence" / "02.wav"));

    nt::RuntimeFixture fixture;
    NT_VERIFY(fixture.start({}, 10000, &generation));
    NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
    NT_VERIFY(awaitScan(fixture, root));

    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_revision WHERE rule='org.muzaiten.local-content-match/1'"), 0);
    NT_COMPARE(sqlInt(coreDb, "SELECT count(*) FROM ops_binding_audio_proof WHERE audio_basis='flac-streaminfo-md5'"), 0);
    NT_VERIFY(fixture.shutdown());
}

NT_MAIN(CoreExactContentIdentityTest)
