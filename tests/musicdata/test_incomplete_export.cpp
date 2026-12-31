#include "musicdata/TransformRecords.h"

#include <cerrno>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <sys/syscall.h>
#include <unistd.h>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

fs::path output;
int writeError = 0, syncError = 0;
bool removable = true;
std::function<void()> beforeFailure;

int refused(int error)
{
    if (beforeFailure) std::exchange(beforeFailure, {})();
    errno = error;
    return -1;
}

bool writesOutput(int fd)
{
    std::error_code error;
    return fs::read_symlink("/proc/self/fd/" + std::to_string(fd), error) == output;
}

}

// A drive without hard links that stops half way through the copy.
extern "C" int link(const char *, const char *) noexcept
{
    errno = EPERM;
    return -1;
}

extern "C" ssize_t write(int fd, const void *data, std::size_t size)
{
    if (writeError == 0 || !writesOutput(fd))
        return ::syscall(SYS_write, fd, data, size);
    if (size > 4) return ::syscall(SYS_write, fd, data, 4);
    return refused(writeError);
}

extern "C" int fsync(int fd)
{
    if (syncError != 0 && writesOutput(fd)) return refused(syncError);
    return static_cast<int>(::syscall(SYS_fsync, fd));
}

extern "C" int unlink(const char *path) noexcept
{
    if (!removable && output == path) {
        errno = EROFS;
        return -1;
    }
    return static_cast<int>(::syscall(SYS_unlink, path));
}

int main()
try {
    auto pattern = (fs::temp_directory_path() / "mdm-incomplete-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        return 1;
    const fs::path directory(pattern);
    struct Cleanup {
        const fs::path &path;
        ~Cleanup() { removable = true; std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{directory};
    output = directory / "output";
    const auto publish = [&](std::string_view text) -> std::string {
        try {
            TransformContext context({});
            OutputStage stage(output, context);
            stage.output() << text;
            stage.publish();
            return {};
        } catch (const OutputError &error) {
            return std::string(error.what()) + ": " + error.message;
        } catch (const CodecError &error) {
            return error.what();
        }
    };
    const auto contents = [&] {
        std::ifstream file(output, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    const auto expect = [](bool ok, std::string_view what, std::string_view got) {
        if (!ok) throw std::runtime_error(std::string(what) + ": " + std::string(got));
    };

    writeError = ENOSPC;
    auto answer = publish("contents");
    expect(!fs::exists(output), "a full drive keeps an incomplete file", contents());
    expect(answer == "RESOURCE-REFUSED: There is not enough free space for this file. Nothing was saved.", "full drive", answer);
    writeError = 0;
    syncError = EIO;
    answer = publish("contents");
    expect(!fs::exists(output), "a failed sync keeps the file", contents());
    expect(answer == "TRANSFORM-IO: The file could not be written. Nothing was saved.", "failed sync", answer);
    syncError = 0;
    answer = publish("earlier");
    expect(answer.empty() && contents() == "earlier", "the name stays taken", answer);

    // An earlier export of the same name is never opened, changed or removed.
    writeError = ENOSPC;
    answer = publish("contents");
    expect(answer == "OUTPUT-EXISTS" && contents() == "earlier", "earlier export", answer + contents());
    fs::remove(output);

    // Another program may take the name while the copy runs.
    beforeFailure = [&] {
        const auto other = directory / "other";
        std::ofstream(other) << "another program";
        fs::rename(other, output);
    };
    answer = publish("contents");
    expect(answer.ends_with("Nothing was saved."), "name taken over", answer);
    expect(contents() == "another program", "the other program's file is gone", contents());
    fs::remove(output);

    // The drive may refuse the removal as well.
    removable = false;
    answer = publish("contents");
    expect(answer.ends_with("Delete the incomplete file " + output.string() + " before you try again."), "removal refused", answer);
    expect(contents() == "cont", "incomplete file", contents());
    removable = true;
    fs::remove(output);
    expect(fs::is_empty(directory), "leftovers", "");
    return 0;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 2;
}
