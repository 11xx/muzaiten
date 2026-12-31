#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/SqliteDb.h"
#include "projections/MappedProjection.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

using namespace muzaiten::projections;

namespace {
constexpr std::array<char, 8> kTestMagic = {'M', 'Z', 'T', 'T', 'S', 'T', '1', '\0'};
constexpr std::uint32_t kTestVersion = 1;
} // namespace

class MappedProjectionTest final {
public:
    NT_SUITE(MappedProjectionTest)
        NT_CASE(roundTripSectionsAndVerifyChecksum)
        NT_CASE(writeRemovesWhatAKilledProcessLeft)
        NT_CASE(rejectsCorruptStaleWrongVersionAndNonLocalFs)
        NT_CASE(concurrentAtomicSwapKeepsOldSnapshotValid)
        NT_CASE(sqliteStampDetectsWalWritesAndCheckpoints)
        NT_CASE(sqliteStampKeepsTheLocksOfOpenConnections)
        NT_CASE(sqliteStampReleasesDeletedFiles)
    NT_END_SUITE()

    void roundTripSectionsAndVerifyChecksum()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string pathStd = dir.filePathString("sample.idx");

        const std::vector<std::uint64_t> ids = {10, 20, 30, 40, 50};
        const std::vector<float> vals = {1.5F, -2.25F, 3.75F, 0.0F};
        const std::string text = "hello-mapped-projection";

        const std::array<SectionSpec, 3> sections{{
            {1, 8, std::as_bytes(std::span(ids))},
            {2, 16, std::as_bytes(std::span(vals))},
            {3, 1, std::span(reinterpret_cast<const std::byte *>(text.data()), text.size())},
        }};

        std::string err;
        NT_VERIFY2(writeMappedProjection(pathStd, kTestMagic, kTestVersion, "stamp-v1", sections, &err),
            err);

        OpenOptions opts;
        opts.expectedStamp = "stamp-v1";
        opts.verifyPayloadChecksum = true;
        opts.ignoreEnvDisable = true;
        const auto res = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
        NT_VERIFY2(static_cast<bool>(res), res.error);
        NT_COMPARE(res.failure, OpenFailure::None);
        NT_COMPARE(res.snapshot->stamp(), std::string_view("stamp-v1"));
        NT_VERIFY(res.snapshot->verifyPayloadChecksum());

        const auto gotIds = res.snapshot->sectionAs<std::uint64_t>(1);
        NT_VERIFY(gotIds.has_value());
        NT_COMPARE(gotIds->size(), ids.size());
        for (std::size_t i = 0; i < ids.size(); ++i) {
            NT_COMPARE((*gotIds)[i], ids[i]);
        }

        const auto gotVals = res.snapshot->sectionAs<float>(2);
        NT_VERIFY(gotVals.has_value());
        NT_COMPARE(gotVals->size(), vals.size());
        NT_COMPARE((*gotVals)[0], 1.5F);
        NT_COMPARE((*gotVals)[2], 3.75F);

        const auto gotText = res.snapshot->sectionAs<char>(3);
        NT_VERIFY(gotText.has_value());
        NT_COMPARE(std::string_view(gotText->data(), gotText->size()), std::string_view(text));
        NT_VERIFY(!res.snapshot->section(999).has_value());
    }

    void writeRemovesWhatAKilledProcessLeft()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string path = dir.filePathString("sample.idx");
        const auto leave = [&](const std::string &name, std::chrono::hours age) {
            const std::filesystem::path file = dir.filePath(name);
            NT_VERIFY(nt::writeFile(file, std::string("half")));
            std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - age);
            return file;
        };
        using std::chrono::hours;
        const auto oldWrite = leave("sample.idx.tmp.123.4", hours(2));
        const auto oldRatings = leave("sample.idx.ratings-staged-1", hours(2));
        const auto running = leave("sample.idx.tmp.124.0", hours(0));
        const auto otherIndex = leave("other.idx.tmp.123.4", hours(2));

        const std::vector<std::uint64_t> ids = {1, 2, 3};
        const std::array<SectionSpec, 1> sections{{{1, 8, std::as_bytes(std::span(ids))}}};
        NT_VERIFY(writeMappedProjection(path, kTestMagic, kTestVersion, "stamp", sections));
        NT_VERIFY(std::filesystem::exists(path));
        NT_VERIFY(!std::filesystem::exists(oldWrite));
        NT_VERIFY(!std::filesystem::exists(oldRatings));
        NT_VERIFY(std::filesystem::exists(running));
        NT_VERIFY(std::filesystem::exists(otherIndex));
    }

    void rejectsCorruptStaleWrongVersionAndNonLocalFs()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path path = dir.filePath("check.idx");
        const std::string pathStd = path.string();

        const std::vector<std::uint32_t> data = {1, 2, 3, 4, 5, 6, 7, 8};
        const std::array<SectionSpec, 1> sections{{{1, 8, std::as_bytes(std::span(data))}}};
        NT_VERIFY(writeMappedProjection(pathStd, kTestMagic, kTestVersion, "stamp-A", sections));

        // Stale stamp rejected
        {
            OpenOptions opts;
            opts.expectedStamp = "stamp-B";
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
            NT_VERIFY(!res);
            NT_COMPARE(res.failure, OpenFailure::StampMismatch);
        }

        // Wrong version rejected
        {
            OpenOptions opts;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(pathStd, kTestMagic, kTestVersion + 1, opts);
            NT_VERIFY(!res);
            NT_COMPARE(res.failure, OpenFailure::BadVersion);
        }

        // Wrong magic rejected
        {
            OpenOptions opts;
            opts.ignoreEnvDisable = true;
            constexpr std::array<char, 8> otherMagic = {'O', 'T', 'H', 'E', 'R', '!', '!', '\0'};
            const auto res = openMappedProjection(pathStd, otherMagic, kTestVersion, opts);
            NT_VERIFY(!res);
            NT_COMPARE(res.failure, OpenFailure::BadMagic);
        }

        // Non-local filesystem hook falls back cleanly
        {
            OpenOptions opts;
            opts.forceRejectFilesystem = true;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
            NT_VERIFY(!res);
            NT_COMPARE(res.failure, OpenFailure::NonLocalFilesystem);
        }

        // Payload bitflip detected by verifyPayloadChecksum
        {
            const auto sz = nt::fileSize(path);
            NT_VERIFY(sz.has_value());
            NT_VERIFY(*sz >= 12);
            std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
            NT_VERIFY(f.is_open());
            const auto pos = static_cast<std::streamoff>(*sz - 12);
            f.seekg(pos);
            char b = 0;
            NT_VERIFY(static_cast<bool>(f.read(&b, 1)));
            b = static_cast<char>(b ^ 0x5A);
            f.seekp(pos);
            NT_VERIFY(static_cast<bool>(f.write(&b, 1)));
            f.close();

            OpenOptions opts;
            opts.verifyPayloadChecksum = true;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
            NT_VERIFY(!res);
            NT_COMPARE(res.failure, OpenFailure::CorruptHeader);
        }

        // Header corruption detected even without verifyPayloadChecksum
        {
            NT_VERIFY(writeMappedProjection(pathStd, kTestMagic, kTestVersion, "stamp-A", sections));
            std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
            NT_VERIFY(f.is_open());
            f.seekp(64); // stamp byte covered by headerChecksum
            const char x = 'Z';
            NT_VERIFY(static_cast<bool>(f.write(&x, 1)));
            f.close();

            OpenOptions opts;
            opts.ignoreEnvDisable = true;
            const auto res = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
            NT_VERIFY(!res);
            NT_COMPARE(res.failure, OpenFailure::CorruptHeader);
        }
    }

    void concurrentAtomicSwapKeepsOldSnapshotValid()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string pathStd = dir.filePathString("swap.idx");

        std::vector<std::uint64_t> initial(4096, 0xCAFEBABE12345678ULL);
        const std::array<SectionSpec, 1> initSec{{{1, 8, std::as_bytes(std::span(initial))}}};
        NT_VERIFY(writeMappedProjection(pathStd, kTestMagic, kTestVersion, "gen-0", initSec));

        OpenOptions opts;
        opts.ignoreEnvDisable = true;
        const auto pinned = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
        NT_VERIFY(static_cast<bool>(pinned));

        // Atomically replace the target file 25 times from a writer thread while reading pinned snapshot
        std::atomic<bool> writerOk{true};
        std::thread writer([&] {
            for (int gen = 1; gen <= 25; ++gen) {
                std::vector<std::uint64_t> payload(
                    2048U + static_cast<std::size_t>(gen) * 37U,
                    static_cast<std::uint64_t>(gen));
                const std::array<SectionSpec, 1> sec{{{1, 8, std::as_bytes(std::span(payload))}}};
                const std::string stamp = "gen-" + std::to_string(gen);
                if (!writeMappedProjection(pathStd, kTestMagic, kTestVersion, stamp, sec)) {
                    writerOk.store(false);
                    break;
                }
            }
        });

        for (int iter = 0; iter < 50; ++iter) {
            const auto s = pinned.snapshot->sectionAs<std::uint64_t>(1);
            NT_VERIFY(s.has_value());
            NT_COMPARE(s->size(), initial.size());
            NT_COMPARE((*s)[0], std::uint64_t{0xCAFEBABE12345678ULL});
            NT_COMPARE((*s)[4095], std::uint64_t{0xCAFEBABE12345678ULL});
            NT_VERIFY(pinned.snapshot->verifyPayloadChecksum());
        }
        writer.join();
        NT_VERIFY(writerOk.load());

        const auto latest = openMappedProjection(pathStd, kTestMagic, kTestVersion, opts);
        NT_VERIFY(static_cast<bool>(latest));
        NT_COMPARE(latest.snapshot->stamp(), std::string_view("gen-25"));
        const auto latestSec = latest.snapshot->sectionAs<std::uint64_t>(1);
        NT_VERIFY(latestSec.has_value());
        NT_COMPARE((*latestSec)[0], std::uint64_t{25});
    }

    void sqliteStampDetectsWalWritesAndCheckpoints()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::filesystem::path dbPath = dir.filePath("test.sqlite");
        const std::string dbPathStd = dbPath.string();
        {
            auto db = muzaiten::native::SqliteDb::open(dbPath);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec("PRAGMA journal_mode=WAL").has_value());
            NT_VERIFY(db->exec("CREATE TABLE t(id INTEGER PRIMARY KEY, v TEXT)").has_value());
            NT_VERIFY(db->exec("INSERT INTO t VALUES(1, 'alpha')").has_value());

            const std::string s1 = sqliteFileStamp(dbPathStd);
            NT_VERIFY(!s1.empty());

            // In-place update inside WAL changes stamp immediately
            NT_VERIFY(db->exec("UPDATE t SET v = 'bravo' WHERE id = 1").has_value());
            const std::string s2 = sqliteFileStamp(dbPathStd);
            NT_VERIFY(!s2.empty());
            NT_VERIFY(s1 != s2);

            // Checkpoint TRUNCATE changes stamp again
            NT_VERIFY(db->exec("PRAGMA wal_checkpoint(TRUNCATE)").has_value());
            const std::string s3 = sqliteFileStamp(dbPathStd);
            NT_VERIFY(!s3.empty());
            NT_VERIFY(s2 != s3);
        }
    }

    void sqliteStampKeepsTheLocksOfOpenConnections()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string path = dir.filePathString("locked.sqlite");
        // An open-file-description lock conflicts with the POSIX locks of this
        // process too, so it shows them. These descriptors outlive the reader,
        // because closing one would drop the locks under test.
        std::vector<int> probes;
        const auto closeProbes = nt::makeScopeGuard([&] {
            for (const int fd : probes) ::close(fd);
        });
        const auto locked = [&](const std::string &file) {
            const int fd = ::open(file.c_str(), O_RDWR | O_CLOEXEC);
            NT_VERIFY(fd >= 0);
            probes.push_back(fd);
            struct flock lock{};
            lock.l_type = F_WRLCK;
            lock.l_whence = SEEK_SET;
            NT_COMPARE(::fcntl(fd, F_OFD_GETLK, &lock), 0);
            return lock.l_type != F_UNLCK;
        };

        auto reader = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(reader.has_value());
        NT_VERIFY(reader->exec("PRAGMA journal_mode=WAL").has_value());
        NT_VERIFY(reader->exec("CREATE TABLE t(v)").has_value());
        NT_VERIFY(reader->exec("INSERT INTO t VALUES(1)").has_value());
        NT_VERIFY(reader->exec("BEGIN").has_value());
        NT_VERIFY(reader->exec("SELECT v FROM t").has_value());
        NT_VERIFY(locked(path));
        NT_VERIFY(locked(path + "-shm"));

        NT_VERIFY(!sqliteFileStamp(path).empty());
        NT_VERIFY(locked(path));
        NT_VERIFY(locked(path + "-shm"));
        NT_VERIFY(reader->exec("COMMIT").has_value());
    }

    void sqliteStampReleasesDeletedFiles()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const auto openFiles = [] {
            return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                                 std::filesystem::directory_iterator{});
        };
        const auto stampOnce = [&](int run) {
            const std::string path = dir.filePathString("run-" + std::to_string(run) + ".sqlite");
            {
                auto db = muzaiten::native::SqliteDb::open(path);
                NT_VERIFY(db.has_value());
                NT_VERIFY(db->exec("PRAGMA journal_mode=WAL").has_value());
                NT_VERIFY(db->exec("CREATE TABLE t(v)").has_value());
                NT_VERIFY(!sqliteFileStamp(path).empty());
            }
            std::filesystem::remove(path);
        };
        stampOnce(0);
        const auto before = openFiles();
        for (int run = 1; run <= 20; ++run) stampOnce(run);
        NT_VERIFY(openFiles() <= before + 2);
    }
};

NT_MAIN(MappedProjectionTest)
