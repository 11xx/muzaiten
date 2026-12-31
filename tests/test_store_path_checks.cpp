#include "app/StorePathChecks.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <fcntl.h>
#include <filesystem>
#include <string>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

class StorePathChecksTest final {
public:
    NT_SUITE(StorePathChecksTest)
        NT_CASE(fileThatAnotherProgramRemovesIsNotRefused)
        NT_CASE(secondNameForAStoreFileIsRefused)
    NT_END_SUITE()

    void fileThatAnotherProgramRemovesIsNotRefused();
    void secondNameForAStoreFileIsRefused();
};

namespace {

void touch(const fs::path &path)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    NT_VERIFY(fd >= 0);
    ::close(fd);
}

} // namespace

void StorePathChecksTest::fileThatAnotherProgramRemovesIsNotRefused()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const fs::path root = fs::canonical(dir.pathString());
    const fs::path store = root / "core.sqlite";
    touch(store);

    // SQLite removes its side files when the last program closes the store.
    std::jthread other([wal = store.string() + "-wal"](std::stop_token stop) {
        while (!stop.stop_requested()) {
            const int fd = ::open(wal.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (fd >= 0) ::close(fd);
            ::unlink(wal.c_str());
        }
    });
    std::string refused;
    for (int i = 0; i < 20000 && refused.empty(); ++i) {
        try {
            StorePaths::checkDatabase(store.string(), root, i % 2 == 0);
            (void)StorePaths::privateFile(store.string() + "-wal");
        } catch (const StorePaths::Refusal &error) {
            refused = error.what();
        }
    }
    other.request_stop();
    other.join();
    NT_COMPARE(refused, std::string());
}

void StorePathChecksTest::secondNameForAStoreFileIsRefused()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const fs::path root = fs::canonical(dir.pathString());
    const fs::path store = root / "core.sqlite";
    touch(store);
    StorePaths::checkDatabase(store.string(), root);
    fs::create_hard_link(store, root / "other-name");
    NT_VERIFY_THROWS(StorePaths::checkDatabase(store.string(), root), StorePaths::Refusal);
    NT_VERIFY_THROWS(StorePaths::privateFile(store), StorePaths::Refusal);
}

NT_MAIN(StorePathChecksTest)
