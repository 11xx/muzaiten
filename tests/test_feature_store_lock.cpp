#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "features/FeatureStoreLock.h"
#include "native/SqliteDb.h"

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace {

// Canonical spelling of the temporary root, so expected paths survive a symlinked TMPDIR.
std::string canonicalRoot(const nt::TempDir &dir)
{
    std::error_code ec;
    const auto canon = std::filesystem::canonical(dir.path(), ec);
    return ec ? dir.pathString() : canon.string();
}

bool makeSymlink(const std::string &target, const std::string &path)
{
    std::error_code error;
    std::filesystem::create_symlink(target, path, error);
    return !error;
}

bool mkpath(const std::string &path)
{
    std::error_code error;
    std::filesystem::create_directories(path, error);
    return !error;
}

bool touch(const std::string &path)
{
    return nt::writeFile(path, "");
}

bool isDir(const std::string &path)
{
    std::error_code error;
    return std::filesystem::is_directory(path, error) && !error;
}

std::string canonicalPath(const std::string &path)
{
    std::error_code error;
    const auto canon = std::filesystem::canonical(path, error);
    return error ? std::string{} : canon.string();
}

} // namespace

class FeatureStoreLockTest final {
public:
    NT_SUITE(FeatureStoreLockTest)
        NT_CASE(directoryAndFileAliasesShareOneIdentity)
        NT_CASE(absentStoreThroughAliasedDirectoryKeepsCanonicalSpelling)
        NT_CASE(danglingSymlinkChainResolvesToTarget)
        NT_CASE(relativeSpellingMatchesAbsolute)
        NT_CASE(prepareDirectoryCreatesAbsentParentsThroughAliases)
        NT_CASE(danglingParentDirectoryCreatesStoreThroughItsTarget)
        NT_CASE(chainedAndRelativeDanglingDirectoriesResolve)
        NT_CASE(dotDotInSymlinkTargetFollowsKernelAfterAliasExpansion)
        NT_CASE(unresolvableSymlinkCycleYieldsNoCoordinate)
        NT_CASE(liveOwnerExcludesEverySpellingOfTheStore)
        NT_CASE(idlePlayerDoesNotKeepALargeLog)
    NT_END_SUITE()

    void directoryAndFileAliasesShareOneIdentity();
    void absentStoreThroughAliasedDirectoryKeepsCanonicalSpelling();
    void danglingSymlinkChainResolvesToTarget();
    void relativeSpellingMatchesAbsolute();
    void prepareDirectoryCreatesAbsentParentsThroughAliases();
    void danglingParentDirectoryCreatesStoreThroughItsTarget();
    void chainedAndRelativeDanglingDirectoriesResolve();
    void dotDotInSymlinkTargetFollowsKernelAfterAliasExpansion();
    void unresolvableSymlinkCycleYieldsNoCoordinate();
    void liveOwnerExcludesEverySpellingOfTheStore();
    void idlePlayerDoesNotKeepALargeLog();
};

void FeatureStoreLockTest::directoryAndFileAliasesShareOneIdentity()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    NT_VERIFY(mkpath(base + "/other"));
    NT_VERIFY(touch(base + "/real/features.sqlite"));
    NT_VERIFY(makeSymlink(base + "/real", base + "/alias"));
    NT_VERIFY(makeSymlink("../real/features.sqlite", base + "/other/features.sqlite"));

    const std::string canonical = base + "/real/features.sqlite";
    NT_COMPARE(FeatureStoreLock::identity(canonical), canonical);
    NT_COMPARE(FeatureStoreLock::identity(base + "/alias/features.sqlite"), canonical);
    NT_COMPARE(FeatureStoreLock::identity(base + "/other/features.sqlite"), canonical);
    NT_COMPARE(FeatureStoreLock::lockPath(base + "/other/features.sqlite"), canonical + ".lock");
}

void FeatureStoreLockTest::absentStoreThroughAliasedDirectoryKeepsCanonicalSpelling()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    NT_VERIFY(makeSymlink(base + "/real", base + "/alias"));

    // The subdirectory and the store are both absent; identity must not create either.
    const std::string expected = base + "/real/fresh/features.sqlite";
    NT_COMPARE(FeatureStoreLock::identity(base + "/alias/fresh/features.sqlite"), expected);
    NT_VERIFY(!nt::fileExists(base + "/real/fresh"));
}

void FeatureStoreLockTest::danglingSymlinkChainResolvesToTarget()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    NT_VERIFY(mkpath(base + "/other"));
    NT_VERIFY(makeSymlink("../real/absent.sqlite", base + "/other/absent-link.sqlite"));
    NT_VERIFY(makeSymlink("absent-link.sqlite", base + "/other/second-link.sqlite"));

    const std::string expected = base + "/real/absent.sqlite";
    NT_VERIFY(!nt::fileExists(expected));
    NT_COMPARE(FeatureStoreLock::identity(base + "/other/absent-link.sqlite"), expected);
    NT_COMPARE(FeatureStoreLock::identity(base + "/other/second-link.sqlite"), expected);
}

void FeatureStoreLockTest::relativeSpellingMatchesAbsolute()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    NT_VERIFY(mkpath(base + "/other"));
    NT_VERIFY(touch(base + "/real/features.sqlite"));

    std::error_code ec;
    const auto previous = std::filesystem::current_path(ec);
    NT_VERIFY(!ec);
    const auto restoreCwd = nt::makeScopeGuard([&] {
        std::error_code restoreEc;
        std::filesystem::current_path(previous, restoreEc);
    });

    std::filesystem::current_path(base + "/real", ec);
    NT_VERIFY(!ec);
    const std::string fromReal = FeatureStoreLock::identity("features.sqlite");
    std::filesystem::current_path(base + "/other", ec);
    NT_VERIFY(!ec);
    const std::string fromOther = FeatureStoreLock::identity("../real/features.sqlite");

    const std::string canonical = base + "/real/features.sqlite";
    NT_COMPARE(fromReal, canonical);
    NT_COMPARE(fromOther, canonical);
}

void FeatureStoreLockTest::prepareDirectoryCreatesAbsentParentsThroughAliases()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    NT_VERIFY(makeSymlink(base + "/real", base + "/alias"));

    const std::string store = base + "/alias/fresh/features.sqlite";
    NT_VERIFY(FeatureStoreLock::prepareDirectory(store));
    NT_VERIFY(isDir(base + "/real/fresh"));
    NT_VERIFY(FeatureStoreLock::prepareDirectory(store));

    // The lock file can now be created beside the store that a later write creates.
    FeatureStoreLock::FileLock lock(FeatureStoreLock::lockPath(store));
    NT_VERIFY(lock.tryLock(0));
}

void FeatureStoreLockTest::danglingParentDirectoryCreatesStoreThroughItsTarget()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    // The directory alias points at a directory that does not exist yet.
    NT_VERIFY(makeSymlink(base + "/real/fresh", base + "/dangling-alias"));

    const std::string typed = base + "/dangling-alias/features.sqlite";
    const std::string expected = base + "/real/fresh/features.sqlite";
    NT_COMPARE(FeatureStoreLock::identity(typed), expected);
    NT_VERIFY(!nt::fileExists(base + "/real/fresh"));

    NT_VERIFY(FeatureStoreLock::prepareDirectory(typed));
    NT_VERIFY(isDir(base + "/real/fresh"));

    // The typed spelling creates the store at the identity, and the lock sits beside it.
    NT_VERIFY(touch(typed));
    NT_VERIFY(nt::fileExists(expected));
    FeatureStoreLock::FileLock lock(FeatureStoreLock::lockPath(typed));
    NT_VERIFY(lock.tryLock(0));
    NT_VERIFY(nt::fileExists(expected + ".lock"));
}

void FeatureStoreLockTest::chainedAndRelativeDanglingDirectoriesResolve()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real/other"));
    NT_VERIFY(mkpath(base + "/nest"));
    NT_VERIFY(makeSymlink(base + "/real/fresh", base + "/first-alias"));
    NT_VERIFY(makeSymlink("first-alias", base + "/second-alias"));
    NT_VERIFY(makeSymlink("../real/fresh", base + "/nest/relative-alias"));

    const std::string expected = base + "/real/fresh/features.sqlite";
    NT_COMPARE(FeatureStoreLock::identity(base + "/second-alias/features.sqlite"), expected);
    NT_COMPARE(FeatureStoreLock::identity(base + "/nest/relative-alias/features.sqlite"), expected);
    // `..` after a dangling directory alias continues from its target, as the kernel does once the target exists.
    NT_COMPARE(FeatureStoreLock::identity(base + "/second-alias/../other/features.sqlite"),
        base + "/real/other/features.sqlite");
    NT_VERIFY(!nt::fileExists(base + "/real/fresh"));
}

void FeatureStoreLockTest::dotDotInSymlinkTargetFollowsKernelAfterAliasExpansion()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real/deep/x/y"));
    NT_VERIFY(mkpath(base + "/real/plain/y"));
    NT_VERIFY(touch(base + "/real/deep/x/features.sqlite"));
    NT_VERIFY(makeSymlink("deep/x/y", base + "/real/alias"));
    // The kernel expands `alias` before it applies `..`, so the target is real/deep/x/features.sqlite.
    NT_VERIFY(makeSymlink("alias/../features.sqlite", base + "/real/through-alias.sqlite"));
    // Controls: `..` that follows only real directories, in a relative and an absolute target.
    NT_VERIFY(makeSymlink("plain/y/../../deep/x/features.sqlite", base + "/real/relative-control.sqlite"));
    NT_VERIFY(makeSymlink(base + "/real/plain/y/../../deep/x/features.sqlite", base + "/absolute-control.sqlite"));

    const std::string expected = base + "/real/deep/x/features.sqlite";
    const std::vector<std::string> spellings{
        base + "/real/through-alias.sqlite",
        base + "/real/relative-control.sqlite",
        base + "/absolute-control.sqlite",
    };
    for (const std::string &spelling : spellings) {
        const std::string kernel = canonicalPath(spelling);
        NT_COMPARE(kernel, expected);
        NT_COMPARE(FeatureStoreLock::identity(spelling), kernel);
    }
    NT_COMPARE(FeatureStoreLock::lockPath(base + "/real/through-alias.sqlite"), expected + ".lock");
}

void FeatureStoreLockTest::unresolvableSymlinkCycleYieldsNoCoordinate()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(makeSymlink("b-link", base + "/a-link"));
    NT_VERIFY(makeSymlink("a-link", base + "/b-link"));
    NT_VERIFY(makeSymlink("self-link", base + "/self-link"));
    NT_VERIFY(makeSymlink("loop-dir/sub", base + "/loop-dir"));

    const std::vector<std::string> unresolvable{
        base + "/a-link/features.sqlite",
        base + "/self-link/features.sqlite",
        base + "/loop-dir/features.sqlite",
    };
    for (const std::string &p : unresolvable) {
        NT_VERIFY(FeatureStoreLock::identity(p).empty());
        NT_VERIFY(FeatureStoreLock::lockPath(p).empty());
        NT_VERIFY(!FeatureStoreLock::prepareDirectory(p));
    }
}

void FeatureStoreLockTest::liveOwnerExcludesEverySpellingOfTheStore()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string base = canonicalRoot(dir);
    NT_VERIFY(mkpath(base + "/real"));
    NT_VERIFY(mkpath(base + "/other"));
    NT_VERIFY(touch(base + "/real/features.sqlite"));
    NT_VERIFY(makeSymlink(base + "/real", base + "/alias"));
    NT_VERIFY(makeSymlink("../real/features.sqlite", base + "/other/features.sqlite"));

    FeatureStoreLock::FileLock owner(FeatureStoreLock::lockPath(base + "/real/features.sqlite"));
    NT_VERIFY(owner.tryLock(0));
    const std::vector<std::string> contenders{
        base + "/real/features.sqlite",
        base + "/alias/features.sqlite",
        base + "/other/features.sqlite",
    };
    for (const std::string &contender : contenders) {
        FeatureStoreLock::FileLock attempt(FeatureStoreLock::lockPath(contender));
        NT_VERIFY(!attempt.tryLock(0));
        NT_COMPARE(attempt.error(), FeatureStoreLock::FileLock::Error::LockFailed);
    }

    owner.unlock();
    FeatureStoreLock::FileLock released(FeatureStoreLock::lockPath(base + "/other/features.sqlite"));
    NT_VERIFY(released.tryLock(0));
}

void FeatureStoreLockTest::idlePlayerDoesNotKeepALargeLog()
{
    using muzaiten::native::SqliteDb;
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string store = canonicalRoot(dir) + "/features.sqlite";
    const auto logBytes = [&] { return nt::fileSize(store + "-wal").value_or(0); };
    const auto rows = [](const SqliteDb &db) -> std::int64_t {
        auto count = db.prepare("SELECT count(*) FROM embeddings;");
        if (!count) return -1;
        const auto row = count->step();
        return row && *row ? count->columnInt64(0) : -1;
    };
    const auto analyse = [&](int from) {
        auto writer = SqliteDb::open(store);
        NT_VERIFY(writer.has_value());
        NT_VERIFY(writer->exec("CREATE TABLE IF NOT EXISTS embeddings(id INTEGER PRIMARY KEY, vector BLOB)").has_value());
        NT_VERIFY(writer->exec("BEGIN").has_value());
        for (int i = 0; i < 200; ++i)
            NT_VERIFY(writer->exec("INSERT INTO embeddings VALUES(" + std::to_string(from + i) + ", zeroblob(4000))").has_value());
        NT_VERIFY(writer->exec("COMMIT").has_value());
    };
    analyse(0);
    muzaiten::native::SqliteOpenOptions reading;
    reading.readOnly = true;
    reading.createIfMissing = false;
    reading.walMode = false;
    reading.foreignKeys = false;
    reading.synchronousNormal = false;
    auto player = SqliteDb::open(store, reading);
    NT_VERIFY(player.has_value());
    NT_COMPARE(rows(*player), std::int64_t{200});
    analyse(1000);
    const auto left = logBytes();
    NT_VERIFY(left > 200 * 4000);

    // A log of the usual size stays, and so does one that somebody still uses.
    NT_VERIFY(FeatureStoreLock::shrinkLog(store));
    NT_COMPARE(logBytes(), left);
    {
        FeatureStoreLock::FileLock analysis(FeatureStoreLock::lockPath(store));
        NT_VERIFY(analysis.tryLock(0));
        NT_VERIFY(!FeatureStoreLock::shrinkLog(store, 0));
        NT_COMPARE(logBytes(), left);
    }
    NT_VERIFY(player->exec("BEGIN").has_value());
    NT_COMPARE(rows(*player), std::int64_t{400});
    NT_VERIFY(!FeatureStoreLock::shrinkLog(store, 0));
    NT_VERIFY(player->exec("COMMIT").has_value());

    NT_VERIFY(FeatureStoreLock::shrinkLog(store, 0));
    NT_COMPARE(logBytes(), 0);
    NT_COMPARE(rows(*player), std::int64_t{400});
}

NT_MAIN(FeatureStoreLockTest)
