#include "NativeTest.h"

#include "core/MusicSort.h"
#include "core/Track.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "projections/CatalogueSnapshot.h"
#include "projections/MappedProjection.h"

#include <thread>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

std::string readTrimmedLine(const char *path)
{
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[256]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return {};
    std::string out(buf, static_cast<std::size_t>(n));
    const std::size_t nl = out.find_first_of("\r\n");
    if (nl != std::string::npos) out.resize(nl);
    return out;
}

std::string localHostname()
{
    char buf[256]{};
    if (::gethostname(buf, sizeof(buf) - 1) == 0) {
        buf[sizeof(buf) - 1] = '\0';
        return std::string(buf);
    }
    return {};
}

std::string selfExeBasename()
{
    char exe[PATH_MAX]{};
    const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return "test_audit_repairs";
    exe[n] = '\0';
    const char *slash = std::strrchr(exe, '/');
    return slash != nullptr ? std::string(slash + 1) : std::string(exe);
}

pid_t spawnSleepChild()
{
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::execl("/bin/sleep", "sleep", "30", static_cast<char *>(nullptr));
        ::execl("/usr/bin/sleep", "sleep", "30", static_cast<char *>(nullptr));
        ::_exit(127);
    }
    return pid;
}

void writeRawFile(const std::filesystem::path &path, std::string_view data)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
}

const char *findInstalledUtf8CollationLocale()
{
    static constexpr const char *kCandidates[] = {
        "en_US.UTF-8",
        "en_US.utf8",
        "en_GB.UTF-8",
        "en_GB.utf8",
        "fr_FR.UTF-8",
        "fr_FR.utf8",
        "de_DE.UTF-8",
        "de_DE.utf8",
    };
    for (const char *loc : kCandidates) {
        if (muzaiten::native::isCollationLocaleAvailable(loc)) {
            return loc;
        }
    }
    return nullptr;
}

} // namespace

class AuditRepairsTest final {
public:
    NT_SUITE(AuditRepairsTest)
        NT_CASE(lockFileRecoversLiveUnrelatedPidAndRespectsActiveHolder)
        NT_CASE(localeAwareCollationAndNaturalSort)
        NT_CASE(jsonGetInt64RejectsUint64OverflowWithoutWrap)
        NT_CASE(sqliteFileStampIgnoresShmBytesPastHeader)
        NT_CASE(unicodeCaseFoldGroupsAccentedArtistsAndGenres)
        NT_CASE(catalogueSnapshotHandlesStringPoolReallocationDuringPathIndex)
    NT_END_SUITE()

    void lockFileRecoversLiveUnrelatedPidAndRespectsActiveHolder()
    {
        auto temp = muzaiten::native::ScopedTempDir::create(
            std::filesystem::temp_directory_path(), "mzt-audit-lock-");
        NT_VERIFY(temp.has_value());

        const std::string host = localHostname();
        NT_VERIFY(!host.empty());
        const std::string machineId = readTrimmedLine("/etc/machine-id");
        const std::string bootId = readTrimmedLine("/proc/sys/kernel/random/boot_id");

        const pid_t child = spawnSleepChild();
        NT_VERIFY(child > 0);
        const auto reapChild = muzaiten::native::makeScopeGuard([child]() noexcept {
            ::kill(child, SIGKILL);
            int status = 0;
            while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        });

        // Wait briefly until exec has swapped the child image to sleep.
        bool childIsSleep = false;
        const std::string childCommPath = "/proc/" + std::to_string(static_cast<long>(child)) + "/comm";
        for (int attempt = 0; attempt < 200; ++attempt) {
            if (readTrimmedLine(childCommPath.c_str()) == "sleep") {
                childIsSleep = true;
                break;
            }
            ::usleep(5000);
        }
        NT_VERIFY(childIsSleep);

        // 1. Stale lock record naming a live unrelated PID (simulating PID reuse
        //    after crash/reboot): LockFile must recover even with staleLockTimeMs=0.
        const std::filesystem::path lockPath = temp->path() / "reused.lock";
        {
            const std::string staleRecord = std::to_string(static_cast<long>(child))
                + "\nmuzaiten\n" + host + "\n" + machineId + "\n" + bootId + "\n";
            writeRawFile(lockPath, staleRecord);

            muzaiten::native::LockFile lock(lockPath);
            lock.setStaleLockTimeMs(0);
            NT_VERIFY(lock.tryLock());
            NT_VERIFY(lock.isLocked());

            // 2. While held by an active LockFile instance, a contender must fail.
            muzaiten::native::LockFile contender(lockPath);
            contender.setStaleLockTimeMs(0);
            NT_VERIFY(!contender.tryLock());
            NT_VERIFY(!contender.isLocked());

            lock.unlock();
            NT_VERIFY(!lock.isLocked());

            // After unlock, contender can acquire cleanly.
            NT_VERIFY(contender.tryLock());
            contender.unlock();
        }

        // 3. Stale lock record naming our own PID and exe name, but from a prior
        //    boot ID: must recover immediately via boot ID mismatch.
        if (!bootId.empty()) {
            const std::string priorBoot = (bootId == "00000000-0000-0000-0000-000000000001")
                ? "00000000-0000-0000-0000-000000000002"
                : "00000000-0000-0000-0000-000000000001";
            const std::string rebootRecord = std::to_string(static_cast<long>(::getpid()))
                + "\n" + selfExeBasename() + "\n" + host + "\n" + machineId + "\n" + priorBoot + "\n";
            writeRawFile(lockPath, rebootRecord);

            muzaiten::native::LockFile lock(lockPath);
            lock.setStaleLockTimeMs(0);
            NT_VERIFY(lock.tryLock());
            lock.unlock();
        }

        // Kernel ownership ignores the record: a live process with the recorded
        // number and name does not own an unheld file, an empty record does not
        // weaken a held one, and a released file never leaves two owners.
        for (const std::string &record : {std::string(), std::to_string(static_cast<long>(child))
                 + "\nsleep\n" + host + "\n" + machineId + "\n" + bootId + "\n"}) {
            writeRawFile(lockPath, record);
            muzaiten::native::LockFile lock(lockPath);
            lock.setKernelOwnership();
            NT_VERIFY(lock.tryLock());
            writeRawFile(lockPath, record);
            muzaiten::native::LockFile contender(lockPath);
            contender.setKernelOwnership();
            NT_VERIFY(!contender.tryLock());
            // An owner that goes by the record is refused as well.
            muzaiten::native::LockFile recordOwner(lockPath);
            NT_VERIFY(!recordOwner.tryLock());
            lock.unlock();
            NT_VERIFY(!std::filesystem::exists(lockPath));
            NT_VERIFY(contender.tryLock());
            NT_VERIFY(!lock.tryLock());
            contender.unlock();
        }

        // Starters of both kinds race for a fresh file. Whoever wins keeps it,
        // and nothing left behind blocks the next one.
        for (int round = 0; round < 600; ++round) {
            muzaiten::native::LockFile byRecord(lockPath), byKernel(lockPath);
            byRecord.setStaleLockTimeMs(0);
            byKernel.setKernelOwnership();
            std::atomic<int> ready{0};
            const auto start = [&ready](muzaiten::native::LockFile &lock) {
                ++ready;
                while (ready < 2) std::this_thread::yield();
                return lock.tryLock();
            };
            bool recordWon = false;
            std::jthread other([&] { recordWon = start(byRecord); });
            const bool kernelWon = start(byKernel);
            other.join();
            NT_VERIFY(!(recordWon && kernelWon));
            if (recordWon || kernelWon) NT_VERIFY(std::filesystem::exists(lockPath));
            byRecord.unlock();
            byKernel.unlock();
            muzaiten::native::LockFile next(lockPath);
            next.setStaleLockTimeMs(0);
            NT_VERIFY(next.tryLock());
        }

        // 4. External live lock record without flock whose PID, app name, host,
        //    and boot ID all match the live child must NOT be stolen.
        {
            const std::string liveExternal = std::to_string(static_cast<long>(child))
                + "\nsleep\n" + host + "\n" + machineId + "\n" + bootId + "\n";
            writeRawFile(lockPath, liveExternal);

            muzaiten::native::LockFile contender(lockPath);
            contender.setStaleLockTimeMs(0);
            NT_VERIFY(!contender.tryLock());
            std::error_code ec;
            std::filesystem::remove(lockPath, ec);
        }
    }

    void localeAwareCollationAndNaturalSort()
    {
        using muzaiten::native::compareCollate;
        using muzaiten::native::compareNaturalCaseInsensitive;

        // Locale-independent natural sort invariants.
        NT_VERIFY(compareNaturalCaseInsensitive("Track 2", "Track 11") < 0);
        NT_VERIFY(compareNaturalCaseInsensitive("track 10", "TRACK 2") > 0);
        NT_VERIFY(compareNaturalCaseInsensitive("abc", "ABC") == 0);
        NT_VERIFY(compareNaturalCaseInsensitive("abba", "Zola") < 0);

        // MusicSort uses natural case-insensitive collation on text fields.
        Track tA;
        tA.title = "abba 2";
        Track tB;
        tB.title = "Zola 1";
        Track tC;
        tC.title = "abba 10";
        NT_VERIFY(MusicSort::compareField(MusicSort::SortField::Title, tA, tB) < 0);
        NT_VERIFY(MusicSort::compareField(MusicSort::SortField::Title, tA, tC) < 0);

        // Invalid explicit locale must fall back cleanly without crashing.
        NT_COMPARE(compareCollate("same", "same", "zz_ZZ.NONEXISTENT"), 0);
        NT_VERIFY(compareNaturalCaseInsensitive("Track 2", "Track 10", "zz_ZZ.NONEXISTENT") < 0);

        const char *utf8Locale = findInstalledUtf8CollationLocale();
        if (utf8Locale == nullptr) {
            return;
        }

        // Explicit UTF-8 locale collation: "abba" before "Zola", accented "Émilie"
        // between "Dante" and "Fanny" instead of sorted after ASCII 'Z'.
        NT_VERIFY(compareCollate("abba", "Zola", utf8Locale) < 0);
        NT_VERIFY(compareCollate("Dante", "Émilie", utf8Locale) < 0);
        NT_VERIFY(compareCollate("Émilie", "Fanny", utf8Locale) < 0);

        // Accent-aware natural sort with numeric segments.
        NT_VERIFY(compareNaturalCaseInsensitive("Dante 1", "Émilie 1", utf8Locale) < 0);
        NT_VERIFY(compareNaturalCaseInsensitive("Émilie 2", "Émilie 10", utf8Locale) < 0);
        NT_VERIFY(compareNaturalCaseInsensitive("Émilie 10", "Fanny 1", utf8Locale) < 0);
        NT_VERIFY(compareNaturalCaseInsensitive("abba 2", "Zola 1", utf8Locale) < 0);
        NT_COMPARE(compareNaturalCaseInsensitive("Émilie", "émilie", utf8Locale), 0);
    }

    void jsonGetInt64RejectsUint64OverflowWithoutWrap()
    {
        using muzaiten::native::Json;
        using muzaiten::native::getInt64;
        using muzaiten::native::getInt64Or;
        using muzaiten::native::parseJson;

        constexpr std::int64_t kMaxSigned = std::numeric_limits<std::int64_t>::max();
        constexpr std::uint64_t kMaxSignedU = static_cast<std::uint64_t>(kMaxSigned);
        constexpr std::uint64_t kOverflow = kMaxSignedU + 1ULL;
        constexpr std::uint64_t kMaxUnsigned = std::numeric_limits<std::uint64_t>::max();

        // Direct Json construction.
        NT_COMPARE(getInt64(Json(kMaxSignedU)).value_or(-1), kMaxSigned);
        NT_VERIFY(!getInt64(Json(kOverflow)).has_value());
        NT_VERIFY(!getInt64(Json(kMaxUnsigned)).has_value());
        NT_COMPARE(getInt64Or(Json(kOverflow), -42), std::int64_t{-42});
        NT_COMPARE(getInt64Or(Json(kMaxUnsigned), 99), std::int64_t{99});

        // Parsed from JSON text (must never wrap to negative int64_t).
        const auto parsed = parseJson(
            R"({"max":9223372036854775807,"overflow":9223372036854775808,"u64max":18446744073709551615})");
        NT_VERIFY(parsed.has_value());
        NT_COMPARE(getInt64((*parsed)["max"]).value_or(-1), kMaxSigned);
        NT_VERIFY(!getInt64((*parsed)["overflow"]).has_value());
        NT_VERIFY(!getInt64((*parsed)["u64max"]).has_value());
        NT_COMPARE(getInt64(*parsed, "overflow", 123), std::int64_t{123});
        NT_COMPARE(getInt64(*parsed, "u64max", 456), std::int64_t{456});
    }

    void sqliteFileStampIgnoresShmBytesPastHeader()
    {
        auto temp = muzaiten::native::ScopedTempDir::create(
            std::filesystem::temp_directory_path(), "mzt-audit-stamp-");
        NT_VERIFY(temp.has_value());

        const std::filesystem::path dbPath = temp->path() / "sample.sqlite";
        const std::filesystem::path walPath = temp->path() / "sample.sqlite-wal";
        const std::filesystem::path shmPath = temp->path() / "sample.sqlite-shm";

        std::string dbBytes(4096, '\0');
        std::memcpy(dbBytes.data(), "SQLite format 3\0", 16);
        writeRawFile(dbPath, dbBytes);

        std::string walBytes(256, '\x11');
        writeRawFile(walPath, walBytes);

        std::string shmBytes(4096, '\x22');
        writeRawFile(shmPath, shmBytes);

        const std::string stamp1 = muzaiten::projections::sqliteFileStamp(dbPath.string());
        NT_VERIFY(!stamp1.empty());

        // Mutating WalCkptInfo / aReadMark bytes at offset >= 96 must not change the stamp.
        for (std::size_t i = 96; i < 256; ++i) {
            shmBytes[i] = static_cast<char>(0xA0u ^ (i & 0xFFu));
        }
        writeRawFile(shmPath, shmBytes);
        const std::string stamp2 = muzaiten::projections::sqliteFileStamp(dbPath.string());
        NT_COMPARE(stamp2, stamp1);

        // Mutating WalIndexHdr bytes within [0, 96) MUST change the stamp.
        shmBytes[16] = static_cast<char>(shmBytes[16] ^ 0xFF);
        writeRawFile(shmPath, shmBytes);
        const std::string stamp3 = muzaiten::projections::sqliteFileStamp(dbPath.string());
        NT_VERIFY(stamp3 != stamp1);
    }

    void unicodeCaseFoldGroupsAccentedArtistsAndGenres()
    {
        using muzaiten::native::caseFold;
        using muzaiten::native::toLowerAscii;

        NT_COMPARE(caseFold("Édith Piaf"), caseFold("édith piaf"));
        NT_COMPARE(caseFold("BJÖRK"), caseFold("björk"));
        NT_COMPARE(caseFold("MÚSICA CLÁSSICA"), caseFold("música clássica"));
        // Verify ASCII-only folding would have failed to group these.
        NT_VERIFY(toLowerAscii("Édith Piaf") != toLowerAscii("édith piaf"));
    }

    void catalogueSnapshotHandlesStringPoolReallocationDuringPathIndex()
    {
        auto temp = muzaiten::native::ScopedTempDir::create(
            std::filesystem::temp_directory_path(), "mzt-audit-cat-");
        NT_VERIFY(temp.has_value());

        muzaiten::projections::CatalogueBuildInput input;
        input.searchCacheFormatVersion = 1;
        input.foldVersion = 1;
        input.schemaVersion = 1;
        input.catalogueRevision = 1;

        // Many tracks with distinct deeply nested normPath directories force
        // StringPoolBuilder::m_data to reallocate repeatedly inside indexPathUtf8.
        constexpr std::size_t kTrackCount = 256;
        input.tracks.reserve(kTrackCount);
        for (std::size_t i = 0; i < kTrackCount; ++i) {
            muzaiten::projections::CatalogueBuildTrack item;
            const std::string idx = std::to_string(i);
            const std::string dirA = "library_root_segment_" + idx + "_alpha";
            const std::string dirB = "nested_artist_folder_" + idx + "_beta";
            const std::string dirC = "deep_album_edition_" + idx + "_gamma";
            const std::string fname = "track_" + idx + ".flac";
            const std::string path = "/" + dirA + "/" + dirB + "/" + dirC + "/" + fname;

            item.record.path = path;
            item.record.filename = fname;
            item.record.title = "Track " + idx;
            item.record.artistName = "Artist " + idx;
            item.record.albumArtistName = "Artist " + idx;
            item.record.albumTitle = "Album " + idx;
            item.record.normPath = dirA + "/" + dirB + "/" + dirC + "/" + fname;
            item.record.normFilename = fname;
            item.record.normTitle = "track " + idx;
            item.record.normArtist = "artist " + idx;
            item.record.normAlbumArtist = "artist " + idx;
            item.record.normAlbum = "album " + idx;
            input.tracks.push_back(std::move(item));
        }

        const std::filesystem::path snapPath = temp->path() / "catalogue.proj";
        std::string error;
        NT_VERIFY(muzaiten::projections::writeCatalogueProjection(
            snapPath.string(), "stamp-v1", input, {}, &error));

        auto opened = muzaiten::projections::CatalogueSnapshot::open(snapPath.string(), "stamp-v1");
        NT_VERIFY(opened != nullptr);
        NT_COMPARE(opened->tracks().size(), kTrackCount);
        for (std::size_t i = 0; i < kTrackCount; ++i) {
            const auto &packed = opened->tracks()[i];
            NT_COMPARE(std::string(opened->string(packed.normPath)), input.tracks[i].record.normPath);
        }
    }
};

NT_MAIN(AuditRepairsTest)
