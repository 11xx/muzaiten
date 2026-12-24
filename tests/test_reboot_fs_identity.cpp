#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "app/LegacySource.h"
#include "core/FileIdentity.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "core/Track.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "domain/binding/FileContentProof.h"
#include "features/AnalysisSource.h"
#include "features/FeatureStore.h"
#include "musicdata/Cbor.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/BinaryStream.h"
#include "native/SqliteDb.h"
#include "scanner/FileTagCapture.h"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace domain = muzaiten::domain;
namespace binding = muzaiten::domain::binding;
namespace fs_id = muzaiten::fs_identity;
namespace md = muzaiten::musicdata;

namespace {

bool mkpath(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::uint64_t shiftedAnonymousDev(std::uint64_t liveDev)
{
    const auto liveMinor = minor(static_cast<dev_t>(liveDev));
    const unsigned int nextMinor = (liveMinor == 42u) ? 47u : 42u;
    return static_cast<std::uint64_t>(makedev(0, nextMinor));
}

std::uint64_t shiftedAnonymousDevAlt(std::uint64_t liveDev)
{
    const auto liveMinor = minor(static_cast<dev_t>(liveDev));
    const unsigned int nextMinor = (liveMinor == 91u) ? 95u : 91u;
    return static_cast<std::uint64_t>(makedev(0, nextMinor));
}

bool writeToneWav(const std::filesystem::path &path, std::int16_t sampleValue = 1200)
{
    if (!mkpath(path.parent_path())) return false;
    muzaiten::native::BinaryWriter out;
    constexpr std::uint32_t rate = 44100;
    constexpr std::uint32_t frames = rate / 5;
    constexpr std::uint32_t bytes = frames * 4;
    out.writeBytes("RIFF", 4);
    out.writeLe32(36 + bytes);
    out.writeBytes("WAVEfmt ", 8);
    out.writeLe32(16);
    out.writeLe16(1);
    out.writeLe16(2);
    out.writeLe32(rate);
    out.writeLe32(rate * 4);
    out.writeLe16(4);
    out.writeLe16(16);
    out.writeBytes("data", 4);
    out.writeLe32(bytes);
    for (std::uint32_t i = 0; i < frames; ++i) {
        const std::int16_t v = (i & 1u) ? sampleValue : static_cast<std::int16_t>(-sampleValue);
        out.writeLe16(static_cast<std::uint16_t>(v));
        out.writeLe16(static_cast<std::uint16_t>(v));
    }
    return nt::writeFile(path, out.bytes());
}

domain::FileTagCapture makeWavTagCapture(const std::string &path, const std::string &title, const ScanReadWitness &witness)
{
    MetadataBlob::FullMetadata metadata;
    metadata.tags.emplace("TITLE", std::vector<std::string>{title});
    metadata.tags.emplace("ARTIST", std::vector<std::string>{"Reboot Test Artist"});
    metadata.tags.emplace("ALBUM", std::vector<std::string>{"Reboot Test Album"});
    metadata.rawRatingFields = true;
    const auto encoded = MetadataBlob::encode(metadata);

    Track track;
    track.path = path;
    track.codec = "PCM";
    track.fileSize = witness.signature.size;
    track.fileMtime = witness.signature.mtimeSeconds;
    track.durationMs = 200;
    track.bitrateKbps = 1411;
    track.sampleRateHz = 44100;
    track.channels = 2;
    track.bitDepth = 16;
    track.fullMetadataBlob = encoded.data;
    track.fullMetadataRawSize = encoded.rawSize;
    return muzaiten::scanner::fileTagCaptureFromTrack(track);
}

void execSqlite(const std::string &dbPath, const char *sql)
{
    sqlite3 *raw = nullptr;
    NT_COMPARE(sqlite3_open(dbPath.c_str(), &raw), SQLITE_OK);
    const auto closeDb = nt::makeScopeGuard([&] { if (raw) sqlite3_close(raw); });
    char *err = nullptr;
    const int rc = sqlite3_exec(raw, sql, nullptr, nullptr, &err);
    if (err) {
        const std::string msg(err);
        sqlite3_free(err);
        NT_VERIFY2(rc == SQLITE_OK, msg);
    }
    NT_COMPARE(rc, SQLITE_OK);
    (void)sqlite3_exec(raw, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
}

AppPaths::Profile makeIsolatedProfile(const std::filesystem::path &root)
{
    return AppPaths::Profile{
        root.string(),
        (root / "data").string(),
        (root / "state").string(),
        (root / "cache").string(),
        (root / "config").string(),
    };
}

domain::CoreResult<domain::CoreCommandOutcome> submitCommand(
    domain::DomainCoordinator &owner, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = owner.submit(owner.aliveToken(), std::move(command), [&](auto res) { out = std::move(res); });
    if (!req) return std::unexpected(req.error());
    if (!nt::waitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Busy, "Command timed out"});
    }
    return std::move(*out);
}

std::string querySingleText(const std::string &dbPath, const char *sql)
{
    sqlite3 *raw = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &raw, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        return {};
    }
    const auto closeDb = nt::makeScopeGuard([&] { if (raw) sqlite3_close(raw); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(raw, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    if (sqlite3_step(stmt) != SQLITE_ROW) return {};
    const auto *txt = reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0));
    return txt ? std::string(txt) : std::string();
}

} // namespace

class RebootFsIdentityTest final {
public:
    NT_SUITE(RebootFsIdentityTest)
        NT_CASE(scanWitnessAndFileIdentityPrimitives)
        NT_CASE(coreInstallationHydrationAndRatingSurviveAnonymousDevShift)
        NT_CASE(featureStoreProvenanceSurvivesAnonymousDevShift)
        NT_CASE(checkpointStageOwnershipAndLegacyCutSurviveAnonymousDevShift)
        NT_CASE(desktopControlStaleLockRecoversWithAlivePidReuse)
    NT_END_SUITE()

    void scanWitnessAndFileIdentityPrimitives();
    void coreInstallationHydrationAndRatingSurviveAnonymousDevShift();
    void featureStoreProvenanceSurvivesAnonymousDevShift();
    void checkpointStageOwnershipAndLegacyCutSurviveAnonymousDevShift();
    void desktopControlStaleLockRecoversWithAlivePidReuse();
};

void RebootFsIdentityTest::scanWitnessAndFileIdentityPrimitives()
{
    const auto anonA = static_cast<std::uint64_t>(makedev(0, 42));
    const auto anonB = static_cast<std::uint64_t>(makedev(0, 47));
    const auto blockA = static_cast<std::uint64_t>(makedev(8, 1));
    const auto blockB = static_cast<std::uint64_t>(makedev(8, 2));

    NT_VERIFY(!fs_id::isAnonymousDevice(0));
    NT_VERIFY(fs_id::isAnonymousDevice(anonA));
    NT_VERIFY(fs_id::isAnonymousDevice(anonB));
    NT_VERIFY(!fs_id::isAnonymousDevice(blockA));

    NT_VERIFY(fs_id::devicesMatchPersisted(anonA, anonA));
    NT_VERIFY(fs_id::devicesMatchPersisted(anonA, anonB));
    NT_VERIFY(fs_id::devicesMatchPersisted(blockA, blockA));
    NT_VERIFY(!fs_id::devicesMatchPersisted(blockA, blockB));
    NT_VERIFY(!fs_id::devicesMatchPersisted(anonA, blockA));
    NT_VERIFY(!fs_id::devicesMatchPersisted(blockA, anonA));
    NT_VERIFY(!fs_id::devicesMatchPersisted(0, anonA));
    NT_VERIFY(!fs_id::devicesMatchPersisted(anonA, 0));

    const ScanReadWitness base{{4096, 1700000100, 123456789}, anonA, 987654321ULL, 1700000200, 987654321};
    ScanReadWitness shiftedAnon = base;
    shiftedAnon.device = anonB;

    // Live TOCTOU equality must remain strict even for anonymous devices.
    NT_VERIFY(!(base == shiftedAnon));
    // Persisted matching accepts shifted anonymous minor when all other fields match.
    NT_VERIFY(scanWitnessMatchesPersisted(base, shiftedAnon));

    // Any change to inode, size, mtime, or ctime must reject persisted matching.
    {
        auto diffInode = shiftedAnon;
        diffInode.inode += 1;
        NT_VERIFY(!scanWitnessMatchesPersisted(base, diffInode));

        auto diffSize = shiftedAnon;
        diffSize.signature.size += 1;
        NT_VERIFY(!scanWitnessMatchesPersisted(base, diffSize));

        auto diffMtime = shiftedAnon;
        diffMtime.signature.mtimeSeconds += 1;
        NT_VERIFY(!scanWitnessMatchesPersisted(base, diffMtime));

        auto diffMtimeNs = shiftedAnon;
        diffMtimeNs.signature.mtimeNanoseconds = 123456788;
        NT_VERIFY(!scanWitnessMatchesPersisted(base, diffMtimeNs));

        auto diffCtime = shiftedAnon;
        diffCtime.ctimeSeconds += 1;
        NT_VERIFY(!scanWitnessMatchesPersisted(base, diffCtime));

        auto diffCtimeNs = shiftedAnon;
        diffCtimeNs.ctimeNanoseconds += 1;
        NT_VERIFY(!scanWitnessMatchesPersisted(base, diffCtimeNs));
    }

    // Non-anonymous st_dev shifts must always be rejected.
    ScanReadWitness blockWitnessA = base;
    blockWitnessA.device = blockA;
    ScanReadWitness blockWitnessB = base;
    blockWitnessB.device = blockB;
    NT_VERIFY(!scanWitnessMatchesPersisted(blockWitnessA, blockWitnessB));
    NT_VERIFY(!scanWitnessMatchesPersisted(blockWitnessA, shiftedAnon));

    // Stage device matching (with and without persisted fsid).
    const std::uint64_t fsid1 = 0xfa0f50a97c1d7debULL;
    const std::uint64_t fsid2 = 0x1122334455667788ULL;
    NT_VERIFY(fs_id::stageDeviceMatches(anonA, fsid1, anonB, fsid1));
    NT_VERIFY(!fs_id::stageDeviceMatches(anonA, fsid1, anonB, fsid2));
    NT_VERIFY(!fs_id::stageDeviceMatches(anonA, fsid1, anonB, 0));
    NT_VERIFY(fs_id::stageDeviceMatches(anonA, 0, anonB, fsid1));
    NT_VERIFY(!fs_id::stageDeviceMatches(blockA, 0, blockB, fsid1));
    NT_VERIFY(!fs_id::stageDeviceMatches(blockA, fsid1, blockB, fsid1));

    // Feature provenance version string matching.
    const std::string verAnonA = AnalysisSource::version(base);
    const std::string verAnonB = AnalysisSource::version(shiftedAnon);
    const std::string verBlockA = AnalysisSource::version(blockWitnessA);
    const std::string verBlockB = AnalysisSource::version(blockWitnessB);
    NT_VERIFY(AnalysisSource::versionMatchesPersisted(verAnonA, verAnonB));
    NT_VERIFY(!AnalysisSource::versionMatchesPersisted(verBlockA, verBlockB));
    NT_VERIFY(!AnalysisSource::versionMatchesPersisted(verAnonA, verBlockA));
    NT_VERIFY(!AnalysisSource::versionMatchesPersisted(verAnonA, "malformed"));
}

void RebootFsIdentityTest::coreInstallationHydrationAndRatingSurviveAnonymousDevShift()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    struct stat dirSt {};
    NT_COMPARE(::lstat(temp.pathString().c_str(), &dirSt), 0);
    if (!fs_id::isAnonymousDevice(static_cast<std::uint64_t>(dirSt.st_dev))) {
        NT_SKIP("Temp directory is not on an anonymous-device filesystem (major == 0)");
    }

    const std::filesystem::path profileRoot = temp.filePath("profile");
    const std::filesystem::path musicRoot = temp.filePath("music");
    const std::filesystem::path adHocDir = temp.filePath("adhoc");
    NT_VERIFY(mkpath(profileRoot));
    NT_VERIFY(mkpath(musicRoot));
    NT_VERIFY(mkpath(adHocDir));
    NT_COMPARE(::chmod(profileRoot.c_str(), 0700), 0);

    const std::filesystem::path managedFile = musicRoot / "managed.wav";
    const std::filesystem::path adHocFile = adHocDir / "loose.wav";
    NT_VERIFY(writeToneWav(managedFile, 1200));
    NT_VERIFY(writeToneWav(adHocFile, 2400));

    const std::string musicRootNative = musicRoot.string();
    const std::string managedNative = managedFile.string();
    const std::string adHocNative = adHocFile.string();
    const auto managedWitness = scanPathWitness(managedNative);
    const auto adHocWitness = scanPathWitness(adHocNative);
    NT_VERIFY(managedWitness.has_value());
    NT_VERIFY(adHocWitness.has_value());

    const auto profile = makeIsolatedProfile(profileRoot);
    const auto gen = domain::GenerationId::mint();
    const auto historyPath = domain::HistoryPath::checked(profile, gen);
    NT_VERIFY(historyPath.has_value());

    std::string managedFileId;
    std::int64_t managedVersion = 0;
    std::string adHocFileId;

    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::InitializePair,
            [&](auto value) { ready = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail);
        const auto closeOwner = nt::makeScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)nt::waitFor([&] { return stopped; }, 10000);
        });

        // Verify ops_binding_installation stores a reboot-stable fsid token on Btrfs/tmpfs.
        const std::string coreDbPath = profile.data + "/generations/" + gen.text() + "/core.sqlite";
        const std::string storedInstallDev = querySingleText(coreDbPath, "SELECT device FROM ops_binding_installation WHERE singleton=1");
        NT_VERIFY2(storedInstallDev.starts_with("fsid:"), storedInstallDev);

        // 1. Register scan root and admit managed placement + capture + content proof.
        const auto scan = submitCommand(owner, {md::TypeId::mint("scan").format(),
            domain::BeginFileScan{musicRootNative}, {}});
        NT_VERIFY2(scan.has_value() && scan->fileScan.has_value(), scan ? "" : scan.error().detail);
        const auto token = *scan->fileScan;

        const auto placed = submitCommand(owner, {md::TypeId::mint("place").format(),
            domain::UpdateFilePlacements{token, {ScanFileChange{"managed.wav", std::nullopt, managedWitness->signature, false}}}, {}});
        NT_VERIFY2(placed.has_value() && placed->filePlacements.size() == 1, placed ? "" : placed.error().detail);
        const auto handle = placed->filePlacements.front();

        const auto rootId = binding::FileContentProof::observeRoot(musicRootNative);
        NT_VERIFY(rootId.has_value());
        domain::PendingFileRead pendingRead{
            {token, "managed.wav", handle, managedWitness->signature}, managedNative};
        domain::FileTagCapture tagCapture = makeWavTagCapture(managedNative, "Managed Song", *managedWitness);
        Track dummyTrack;
        dummyTrack.path = managedNative;
        dummyTrack.durationMs = tagCapture.duration;
        dummyTrack.fileSize = tagCapture.size;
        dummyTrack.fileMtime = tagCapture.modified;
        std::atomic_uint64_t bytesRead{0};
        auto contentProof = binding::FileContentProof::read(pendingRead, *managedWitness, dummyTrack, bytesRead, {});
        NT_VERIFY(contentProof != nullptr);

        const auto captured = submitCommand(owner, {md::TypeId::mint("cap").format(),
            domain::CompleteFileCapture{pendingRead.target, *managedWitness, tagCapture, contentProof, rootId}, {}});
        NT_VERIFY2(captured.has_value(), captured ? "" : captured.error().detail);
        managedFileId = handle.file;
        managedVersion = handle.version + 1;

        const auto finished = submitCommand(owner, {md::TypeId::mint("fin").format(),
            domain::FinishFileScan{token, true, ScanRootAvailability::Available, {}}, {}});
        NT_VERIFY2(finished.has_value(), finished ? "" : finished.error().detail);

        // 2. Admit ad-hoc file outside managed root.
        const auto adHocTags = makeWavTagCapture(adHocNative, "Loose AdHoc", *adHocWitness);
        const auto admittedAdHoc = submitCommand(owner, {md::TypeId::mint("adhoc").format(),
            domain::AdmitAdHocLocalFile{adHocNative, *adHocWitness, adHocTags,
                std::vector<std::string>{musicRootNative}, std::nullopt}, {}});
        NT_VERIFY2(admittedAdHoc.has_value() && admittedAdHoc->adHocFile.has_value(),
            admittedAdHoc ? "" : admittedAdHoc.error().detail);
        adHocFileId = admittedAdHoc->adHocFile->file;
    }

    // Simulate a Btrfs reboot with legacy pre-upgrade decimal anonymous st_dev values.
    const std::string coreDbPath = profile.data + "/generations/" + gen.text() + "/core.sqlite";
    const std::uint64_t shiftedDev1 = shiftedAnonymousDev(managedWitness->device);
    const std::uint64_t shiftedDev2 = shiftedAnonymousDevAlt(managedWitness->device);
    const std::uint64_t nonAnonDev = static_cast<std::uint64_t>(makedev(8, 1));
    const auto liveRootId = binding::FileContentProof::observeRoot(musicRootNative);
    NT_VERIFY(liveRootId.has_value());

    const std::string sqlShift =
        "UPDATE ops_binding_installation SET device='" + std::to_string(shiftedDev1) + "' WHERE singleton=1;"
        "UPDATE ops_binding_content SET file_device='" + std::to_string(shiftedDev1)
        + "', root_device='" + std::to_string(shiftedDev1) + "';"
        "INSERT OR REPLACE INTO ops_binding_root(root,epoch,device,inode,overflow) "
        "SELECT root,epoch,'" + std::to_string(shiftedDev2) + "','" + std::to_string(liveRootId->inode)
        + "',0 FROM ops_file_root;"
        "UPDATE ops_adhoc_file SET file_device='" + std::to_string(shiftedDev1) + "';";
    execSqlite(coreDbPath, sqlShift.c_str());

    // Re-open CoreStore and DomainCoordinator and verify hydration, ad-hoc dedup, and rating edits survive.
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto value) { ready = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail);
        const auto closeOwner = nt::makeScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)nt::waitFor([&] { return stopped; }, 10000);
        });

        auto core = domain::CoreStore::open(historyPath->corePath());
        NT_VERIFY2(core.has_value(), core ? "" : core.error().detail);

        // Managed local file hydration via visitLocalFile.
        bool hydratedManaged = false;
        const auto visitManaged = core->visitLocalFile(managedNative, {managedFileId, managedVersion},
            [&](const domain::LocalDirectoryFile &file) {
                hydratedManaged = (file.id == managedFileId && file.observed == *managedWitness);
            });
        NT_VERIFY(visitManaged.has_value());
        NT_VERIFY(hydratedManaged);

        // Ad-hoc local file hydration via visitLocalFile.
        bool hydratedAdHoc = false;
        const auto visitAdHoc = core->visitLocalFile(adHocNative, {adHocFileId, 1},
            [&](const domain::LocalDirectoryFile &file) {
                hydratedAdHoc = (file.id == adHocFileId && file.adHoc && file.observed == *adHocWitness);
            });
        NT_VERIFY(visitAdHoc.has_value());
        NT_VERIFY(hydratedAdHoc);

        // Ad-hoc admission deduplicates against both managed and ad-hoc rows across shifted anonymous dev.
        const auto dedupManaged = submitCommand(owner, {md::TypeId::mint("dedupm").format(),
            domain::AdmitAdHocLocalFile{managedNative, *managedWitness,
                makeWavTagCapture(managedNative, "Managed Song", *managedWitness),
                std::vector<std::string>{musicRootNative}, std::nullopt}, {}});
        NT_VERIFY2(dedupManaged.has_value() && dedupManaged->adHocFile.has_value(),
            dedupManaged ? "" : dedupManaged.error().detail);
        NT_VERIFY(dedupManaged->adHocFile->managed);
        NT_COMPARE(dedupManaged->adHocFile->file, managedFileId);

        const auto dedupAdHoc = submitCommand(owner, {md::TypeId::mint("dedupa").format(),
            domain::AdmitAdHocLocalFile{adHocNative, *adHocWitness,
                makeWavTagCapture(adHocNative, "Loose AdHoc", *adHocWitness),
                std::vector<std::string>{musicRootNative}, std::nullopt}, {}});
        NT_VERIFY2(dedupAdHoc.has_value() && dedupAdHoc->adHocFile.has_value(),
            dedupAdHoc ? "" : dedupAdHoc.error().detail);
        NT_VERIFY(!dedupAdHoc->adHocFile->managed);
        NT_COMPARE(dedupAdHoc->adHocFile->file, adHocFileId);

        // Local rating selection + EditLocalRating + readRatingIntents survive shifted anonymous dev.
        auto sel = core->ratingSelection(managedNative);
        NT_VERIFY(sel.has_value() && sel->has_value());
        auto chosen = **sel;
        chosen.selectedSource = *managedWitness;
        const auto editOutcome = submitCommand(owner, {md::TypeId::mint("edit").format(),
            domain::EditLocalRating{chosen, currentEpochMs(), domain::RatingEdit{80u}}, {}});
        NT_VERIFY2(editOutcome.has_value(), editOutcome ? "" : editOutcome.error().detail);

        auto freshCore = domain::CoreStore::open(historyPath->corePath());
        NT_VERIFY(freshCore.has_value());
        const auto pendingIntents = freshCore->ratingIntents({}, 0, 10);
        NT_VERIFY(pendingIntents.has_value());
        NT_COMPARE(pendingIntents->size(), std::size_t{1});
        NT_COMPARE(pendingIntents->front().target.state, domain::RatingIntentState::Pending);
    }

    // Tamper ops_binding_installation.device to a non-anonymous device -> must be refused.
    execSqlite(coreDbPath,
        ("UPDATE ops_binding_installation SET device='" + std::to_string(nonAnonDev) + "' WHERE singleton=1;").c_str());
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto value) { ready = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail);
        const auto closeOwner = nt::makeScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)nt::waitFor([&] { return stopped; }, 10000);
        });
        auto core = domain::CoreStore::open(historyPath->corePath());
        NT_VERIFY2(core.has_value(), core ? "" : core.error().detail);
        const auto intents = core->ratingIntents({}, 0, 10);
        NT_VERIFY(intents.has_value());
        NT_VERIFY(intents->empty());
    }

    // Restore ops_binding_installation, tamper ops_binding_content.file_device to non-anonymous -> must reject hydration.
    execSqlite(coreDbPath,
        ("UPDATE ops_binding_installation SET device='" + std::to_string(shiftedDev1) + "' WHERE singleton=1;"
         "UPDATE ops_binding_content SET file_device='" + std::to_string(nonAnonDev) + "';").c_str());
    {
        std::optional<domain::CoreResult<void>> ready;
        domain::DomainCoordinator owner(*historyPath, domain::DomainOpen::ExistingPair,
            [&](auto value) { ready = std::move(value); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->has_value() ? "" : ready->error().detail);
        const auto closeOwner = nt::makeScopeGuard([&] {
            bool stopped = false;
            owner.close([&] { stopped = true; });
            (void)nt::waitFor([&] { return stopped; }, 10000);
        });
        auto core = domain::CoreStore::open(historyPath->corePath());
        NT_VERIFY2(core.has_value(), core ? "" : core.error().detail);
        bool hydrated = false;
        NT_VERIFY(core->visitLocalFile(managedNative, {managedFileId, managedVersion},
            [&](const domain::LocalDirectoryFile &) { hydrated = true; }).has_value());
        NT_VERIFY(!hydrated);
    }
}

void RebootFsIdentityTest::featureStoreProvenanceSurvivesAnonymousDevShift()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    struct stat dirSt {};
    NT_COMPARE(::lstat(temp.pathString().c_str(), &dirSt), 0);
    if (!fs_id::isAnonymousDevice(static_cast<std::uint64_t>(dirSt.st_dev))) {
        NT_SKIP("Temp directory is not on an anonymous-device filesystem (major == 0)");
    }

    const std::filesystem::path fileA = temp.filePath("track-a.wav");
    const std::filesystem::path fileB = temp.filePath("track-b.wav");
    NT_VERIFY(writeToneWav(fileA, 1500));
    NT_VERIFY(writeToneWav(fileB, 3000));

    const std::string fileAStd = fileA.string();
    const std::string fileBStd = fileB.string();
    const auto liveA = AnalysisSource::observe(fileAStd);
    const auto liveB = AnalysisSource::observe(fileBStd);
    NT_VERIFY(liveA.has_value() && liveB.has_value());

    // Simulate pre-reboot anonymous st_dev for fileA, and non-anonymous wrong st_dev for fileB.
    ScanReadWitness preRebootA = *liveA;
    preRebootA.device = shiftedAnonymousDev(liveA->device);
    ScanReadWitness wrongBlockB = *liveB;
    wrongBlockB.device = static_cast<std::uint64_t>(makedev(8, 1));

    const std::filesystem::path dbPath = temp.filePath("features.sqlite");
    {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)").has_value());
        NT_VERIFY(db->exec("INSERT INTO meta VALUES('schema_version', '"
            + std::to_string(FeatureStore::maximumSchemaVersion) + "')").has_value());
        NT_VERIFY(db->exec("CREATE TABLE content_groups(id INTEGER PRIMARY KEY)").has_value());
        NT_VERIFY(db->exec("INSERT INTO content_groups VALUES(10), (11)").has_value());
        NT_VERIFY(db->exec("CREATE TABLE files(path TEXT PRIMARY KEY, content_group_id INTEGER, status TEXT NOT NULL DEFAULT 'ok')").has_value());
        NT_VERIFY(db->exec("CREATE TABLE semantic_generations(id INTEGER PRIMARY KEY, capability TEXT, model TEXT, checkpoint_sha256 TEXT, feature_revision TEXT, vector_dim INTEGER, active INTEGER)").has_value());
        NT_VERIFY(db->exec("CREATE TABLE embeddings(content_group_id INTEGER, generation_id INTEGER, dim INTEGER, vector BLOB, PRIMARY KEY(content_group_id, generation_id))").has_value());
        NT_VERIFY(db->exec("CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL, content_key TEXT, scalar_version TEXT)").has_value());
        NT_VERIFY(db->exec("CREATE TABLE analysis_embedding_sources(content_group_id INTEGER, generation_id INTEGER, path TEXT NOT NULL, file_version TEXT NOT NULL, content_key TEXT, PRIMARY KEY(content_group_id, generation_id))").has_value());
        NT_VERIFY(db->exec("INSERT INTO semantic_generations VALUES(1, 'clap', 'fixture', 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', 'rev1', 2, 1)").has_value());

        auto insFile = db->prepare("INSERT INTO files(path, content_group_id) VALUES(?, ?)");
        NT_VERIFY(insFile.has_value());
        auto insSrc = db->prepare("INSERT INTO analysis_file_sources(path, file_version, content_key, scalar_version) VALUES(?, ?, '', NULL)");
        NT_VERIFY(insSrc.has_value());
        auto insEmbSrc = db->prepare("INSERT INTO analysis_embedding_sources(content_group_id, generation_id, path, file_version, content_key) VALUES(?, 1, ?, ?, '')");
        NT_VERIFY(insEmbSrc.has_value());

        for (const auto &[p, gid, w] : {std::tuple{fileAStd, 10, preRebootA}, std::tuple{fileBStd, 11, wrongBlockB}}) {
            insFile->resetAndClear();
            insFile->bind(1, std::string_view(p));
            insFile->bind(2, gid);
            NT_VERIFY(insFile->exec().has_value());
            insSrc->resetAndClear();
            insSrc->bind(1, std::string_view(p));
            insSrc->bind(2, AnalysisSource::version(w));
            NT_VERIFY(insSrc->exec().has_value());
            insEmbSrc->resetAndClear();
            insEmbSrc->bind(1, gid);
            insEmbSrc->bind(2, std::string_view(p));
            insEmbSrc->bind(3, AnalysisSource::version(w));
            NT_VERIFY(insEmbSrc->exec().has_value());
        }
        NT_VERIFY(db->exec("INSERT INTO embeddings VALUES(10, 1, 2, x'0000803f00000000')").has_value());
        NT_VERIFY(db->exec("INSERT INTO embeddings VALUES(11, 1, 2, x'000000000000803f')").has_value());
    }

    FeatureStore store(dbPath.string());
    NT_VERIFY(store.isOpen());

    // Pass live witnesses (representing post-reboot Core observation or live scan).
    const auto selected = store.forSelectedFiles({{fileAStd, *liveA}, {fileBStd, *liveB}});
    NT_VERIFY(selected && selected->isOpen());
    NT_COMPARE(selected->contentGroupForPath(fileAStd), std::int64_t{10});
    NT_COMPARE(selected->contentGroupForPath(fileBStd), std::int64_t{-1});

    const auto embs = selected->embeddingsForGroups({10, 11});
    NT_COMPARE(embs.size(), std::size_t{1});
    NT_VERIFY(embs.contains(10));
    NT_VERIFY(!embs.contains(11));

    // Also verify when Core itself still carries a third shifted anonymous st_dev.
    ScanReadWitness otherAnonA = *liveA;
    otherAnonA.device = shiftedAnonymousDevAlt(liveA->device);
    const auto selectedShifted = store.forSelectedFiles({{fileAStd, otherAnonA}});
    NT_VERIFY(selectedShifted && selectedShifted->isOpen());
    NT_COMPARE(selectedShifted->contentGroupForPath(fileAStd), std::int64_t{10});
    NT_COMPARE(store.selectedGroupPathsForFile({fileAStd, otherAnonA}, {}), std::vector<std::string>{fileAStd});
}

void RebootFsIdentityTest::checkpointStageOwnershipAndLegacyCutSurviveAnonymousDevShift()
{
    nt::TempDir temp;
    NT_VERIFY(temp.isValid());

    struct stat dirSt {};
    NT_COMPARE(::lstat(temp.pathString().c_str(), &dirSt), 0);
    if (!fs_id::isAnonymousDevice(static_cast<std::uint64_t>(dirSt.st_dev))) {
        NT_SKIP("Temp directory is not on an anonymous-device filesystem (major == 0)");
    }

    // 1. FreshStageOwner check across shifted anonymous st_dev (both legacy without fsid and with matching fsid).
    {
        const std::filesystem::path parentDir = temp.filePath("restore-parent");
        NT_VERIFY(mkpath(parentDir));
        NT_COMPARE(::chmod(parentDir.c_str(), 0700), 0);

        const auto gen = domain::GenerationId::mint();
        const std::filesystem::path renamedDir = parentDir / "renamed-profile";
        NT_VERIFY(mkpath(renamedDir));
        NT_COMPARE(::chmod(renamedDir.c_str(), 0700), 0);

        struct stat stageSt {};
        NT_COMPARE(::lstat(renamedDir.c_str(), &stageSt), 0);
        const auto liveFsid = fs_id::filesystemIdForPath(renamedDir.c_str());
        const auto shiftedDev = shiftedAnonymousDev(static_cast<std::uint64_t>(stageSt.st_dev));
        const auto nonAnonDev = static_cast<std::uint64_t>(makedev(8, 1));

        const auto writeOwner = [&](std::uint64_t dev, std::uint64_t fsid) {
            md::Value body = md::object();
            md::setMember(body, "version", md::Value{std::uint64_t{1}});
            md::setMember(body, "kind", md::stringValue("fresh-profile"));
            md::setMember(body, "stage", md::stringValue(".muzaiten-restore-" + gen.text()));
            md::setMember(body, "dev", md::Value{dev});
            md::setMember(body, "ino", md::Value{static_cast<std::uint64_t>(stageSt.st_ino)});
            if (fsid != 0) md::setMember(body, "fsid", md::Value{fsid});
            md::setMember(body, "target", md::stringValue("target-profile"));
            md::setMember(body, "generation", md::stringValue(gen.text()));
            md::setMember(body, "operation", md::stringValue("op-reboot-stage"));
            md::setMember(body, "phase", md::stringValue("initializing"));
            const auto bytes = md::encodeRecord(body);
            const std::filesystem::path ownerPath = parentDir / ".muzaiten-restore.owner";
            NT_VERIFY(nt::writeFile(ownerPath, bytes));
            NT_COMPARE(::chmod(ownerPath.c_str(), 0600), 0);
        };

        const auto profile = makeIsolatedProfile(renamedDir);

        // Legacy v1 owner (no fsid) with shifted anonymous st_dev -> still detected and refused!
        writeOwner(shiftedDev, 0);
        const auto legacyBlocked = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
        NT_VERIFY(!legacyBlocked.has_value());
        NT_COMPARE(legacyBlocked.error().code, domain::CoreErrorCode::RecoveryRequired);

        // Owner with matching fsid and shifted anonymous st_dev -> detected and refused!
        if (liveFsid != 0) {
            writeOwner(shiftedDev, liveFsid);
            const auto fsidBlocked = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
            NT_VERIFY(!fsidBlocked.has_value());
            NT_COMPARE(fsidBlocked.error().code, domain::CoreErrorCode::RecoveryRequired);

            // Wrong fsid -> not matched as unpublished stage.
            writeOwner(shiftedDev, liveFsid ^ 0x1ULL);
            const auto wrongFsid = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
            NT_VERIFY(wrongFsid.has_value());
        }

        // Non-anonymous shifted dev -> not matched.
        writeOwner(nonAnonDev, 0);
        const auto wrongDev = domain::HistoryPath::checkNotUnpublishedFreshRestoreStage(profile);
        NT_VERIFY(wrongDev.has_value());
    }

    // 2. LegacySource cut ownership marker across shifted anonymous st_dev.
    {
        const std::filesystem::path legacyDir = temp.filePath("legacy-store");
        const std::filesystem::path scratchDir = temp.filePath("legacy-scratch");
        NT_VERIFY(mkpath(legacyDir));
        NT_VERIFY(mkpath(scratchDir));
        NT_COMPARE(::chmod(legacyDir.c_str(), 0700), 0);
        NT_COMPARE(::chmod(scratchDir.c_str(), 0700), 0);

        const std::string libPath = (legacyDir / "library.sqlite").string();
        {
            Database legacyDb("reboot-legacy-test");
            NT_VERIFY2(legacyDb.open(libPath), legacyDb.lastError());
        }
        // Leave a non-empty WAL so inspectForStartup exercises Scratch::removeCut().
        {
            sqlite3 *raw = nullptr;
            NT_COMPARE(sqlite3_open(libPath.c_str(), &raw), SQLITE_OK);
            const auto closeDb = nt::makeScopeGuard([&] { if (raw) sqlite3_close(raw); });
            NT_COMPARE(sqlite3_exec(raw,
                "PRAGMA journal_mode=WAL; PRAGMA wal_autocheckpoint=0;"
                "INSERT OR REPLACE INTO app_settings(key,value,updated_at) VALUES('reboot.test','1',1);",
                nullptr, nullptr, nullptr), SQLITE_OK);
            // Hold a second read-only handle open while closing raw so SQLite does not auto-checkpoint WAL on close.
            sqlite3 *pin = nullptr;
            NT_COMPARE(sqlite3_open_v2(libPath.c_str(), &pin, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            NT_COMPARE(sqlite3_prepare_v2(pin, "SELECT count(*) FROM app_settings", -1, &stmt, nullptr), SQLITE_OK);
            NT_COMPARE(sqlite3_step(stmt), SQLITE_ROW);
            sqlite3_close(raw);
            raw = nullptr;
            sqlite3_finalize(stmt);
            sqlite3_close(pin);
        }
        const auto walSz = nt::fileSize(libPath + "-wal");
        NT_VERIFY(walSz.has_value() && *walSz > 0);
        NT_COMPARE(::chmod(libPath.c_str(), 0600), 0);
        NT_COMPARE(::chmod((libPath + "-wal").c_str(), 0600), 0);
        if (nt::fileExists(libPath + "-shm")) {
            NT_COMPARE(::chmod((libPath + "-shm").c_str(), 0600), 0);
        }

        const std::filesystem::path cutDir = scratchDir / "legacy-startup" / "cut";
        NT_VERIFY(mkpath(cutDir));
        NT_COMPARE(::chmod((scratchDir / "legacy-startup").c_str(), 0700), 0);
        NT_COMPARE(::chmod(cutDir.c_str(), 0700), 0);

        struct stat cutSt {};
        NT_COMPARE(::lstat(cutDir.c_str(), &cutSt), 0);
        const auto shiftedDev = shiftedAnonymousDev(static_cast<std::uint64_t>(cutSt.st_dev));

        // Pre-reboot v1 marker with shifted anonymous st_dev -> inspectForStartup reclaims it cleanly.
        const std::filesystem::path shiftedMarker = cutDir
            / (".muzaiten-legacy-cut-v1-" + std::to_string(shiftedDev) + "-" + std::to_string(static_cast<std::uint64_t>(cutSt.st_ino)));
        NT_VERIFY(nt::writeFile(shiftedMarker, ""));
        NT_COMPARE(::chmod(shiftedMarker.c_str(), 0600), 0);
        LegacySource::inspectForStartup(LegacySource::Store::Library, libPath, scratchDir.string(), true);
        NT_VERIFY(!nt::fileExists(cutDir));

        // Foreign non-anonymous v1 marker -> inspectForStartup must refuse and keep the directory intact.
        NT_VERIFY(mkpath(cutDir));
        NT_COMPARE(::chmod(cutDir.c_str(), 0700), 0);
        NT_COMPARE(::lstat(cutDir.c_str(), &cutSt), 0);
        const auto nonAnonDev = static_cast<std::uint64_t>(makedev(8, 1));
        const std::filesystem::path foreignMarker = cutDir
            / (".muzaiten-legacy-cut-v1-" + std::to_string(nonAnonDev) + "-" + std::to_string(static_cast<std::uint64_t>(cutSt.st_ino)));
        NT_VERIFY(nt::writeFile(foreignMarker, ""));
        NT_COMPARE(::chmod(foreignMarker.c_str(), 0600), 0);
        bool refused = false;
        try {
            LegacySource::inspectForStartup(LegacySource::Store::Library, libPath, scratchDir.string(), true);
        } catch (const StartupStorage::Failure &) {
            refused = true;
        }
        NT_VERIFY(refused);
        NT_VERIFY(nt::fileExists(foreignMarker));
    }
}

void RebootFsIdentityTest::desktopControlStaleLockRecoversWithAlivePidReuse()
{
    const char *umberBinEnv = std::getenv("MUZAITEN_UMBER_BINARY");
    const std::string umberBin = umberBinEnv ? std::string(umberBinEnv) : std::string{};
    if (umberBin.empty() || !nt::fileExists(umberBin)) {
        NT_SKIP("MUZAITEN_UMBER_BINARY not set");
    }

    nt::TempDir temp;
    NT_VERIFY(temp.isValid());
    const std::filesystem::path root = temp.filePath("profile");
    const std::filesystem::path stateDir = root / "state";
    const std::filesystem::path runDir = temp.filePath("run");
    NT_VERIFY(mkpath(stateDir));
    NT_VERIFY(mkpath(runDir));
    NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);
    NT_COMPARE(::chmod(runDir.c_str(), 0700), 0);

    char host[256] = {};
    NT_COMPARE(::gethostname(host, sizeof(host) - 1), 0);

    const std::filesystem::path lockPath = stateDir / "desktop.lock";

    auto runUmberProbe = [&]() -> std::pair<int, std::string> {
        nt::ProcessSpec spec;
        spec.executable = umberBin;
        spec.args = {
            "--startup-probe", "--backend", "cpu", "--no-tray",
            "--no-start-runtime", "--runtime-socket", (runDir / "missing.sock").string(),
        };
        spec.env = {
            {"MUZAITEN_STATE_ROOT", root.string()},
            {"XDG_RUNTIME_DIR", runDir.string()},
            {"MUZAITEN_AUDIO_SINK", "fakesink"},
            {"MUZAITEN_DEMO_SILENT_AUDIO", "1"},
            {"SDL_VIDEO_DRIVER", "dummy"},
            {"SDL_RENDER_DRIVER", "software"},
            {"SDL_AUDIO_DRIVER", "dummy"},
            {"MUZAITEN_REFUSE_SECOND_INSTANCE", "1"},
        };
        const auto res = nt::runProcess(spec, 15000);
        if (res.timedOut) {
            return {-1, "timed out"};
        }
        return {res.exitCode, res.stderrData};
    };

    // 1. Stale unheld lock file holding an ALIVE PID (getpid(), simulating post-reboot PID reuse):
    //    must recover desktop.lock (error is about runtime socket, NOT "Another desktop owns this profile").
    {
        const std::string payload = std::to_string(static_cast<std::int64_t>(::getpid()))
            + "\nmuzaiten-umber\n" + std::string(host) + "\n";
        NT_VERIFY(nt::writeFile(lockPath, payload));
        NT_COMPARE(::chmod(lockPath.c_str(), 0600), 0);

        const auto [code, err] = runUmberProbe();
        (void)code;
        NT_VERIFY2(err.find("Another desktop owns this profile") == std::string::npos, err);
        NT_VERIFY2(err.find("cannot acquire this profile's desktop control socket") == std::string::npos, err);
        NT_VERIFY(!nt::fileExists(lockPath));
    }

    // 2. Active flock-held lock file: must refuse and leave the held lock intact!
    {
        const int fd = ::open(lockPath.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        NT_VERIFY(fd >= 0);
        const auto closeFd = nt::makeScopeGuard([&] { ::close(fd); });
        NT_COMPARE(::flock(fd, LOCK_EX | LOCK_NB), 0);
        const std::string payload = std::to_string(static_cast<std::int64_t>(::getpid()))
            + "\nmuzaiten-umber\n" + std::string(host) + "\n";
        NT_COMPARE(::write(fd, payload.data(), payload.size()), static_cast<ssize_t>(payload.size()));

        const auto [code, err] = runUmberProbe();
        NT_VERIFY(code != 0);
        NT_VERIFY2(err.find("Another desktop owns this profile") != std::string::npos, err);
        NT_VERIFY(nt::fileExists(lockPath));
    }
}

NT_MAIN(RebootFsIdentityTest)
