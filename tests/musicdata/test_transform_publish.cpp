#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"

#include <cerrno>
#include <dlfcn.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sys/stat.h>
#include <unistd.h>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

// Behave like a drive formatted as exFAT: no hard links, and every file has
// the owner and mode of the mount.
bool sharedDrive = false;

template<class Call>
Call next(const char *name)
{
    return reinterpret_cast<Call>(::dlsym(RTLD_NEXT, name));
}

void mountAttributes(struct stat *info)
{
    if (!sharedDrive || !S_ISREG(info->st_mode))
        return;
    info->st_mode = S_IFREG | 0777;
    info->st_uid = ::geteuid() + 1;
}

}

extern "C" int link(const char *from, const char *to) noexcept
{
    static const auto real = next<int (*)(const char *, const char *)>("link");
    if (sharedDrive) {
        errno = EPERM;
        return -1;
    }
    return real(from, to);
}

extern "C" int fstat(int fd, struct stat *info) noexcept
{
    static const auto real = next<int (*)(int, struct stat *)>("fstat");
    const int result = real(fd, info);
    if (result == 0)
        mountAttributes(info);
    return result;
}

extern "C" int lstat(const char *path, struct stat *info) noexcept
{
    static const auto real = next<int (*)(const char *, struct stat *)>("lstat");
    const int result = real(path, info);
    if (result == 0)
        mountAttributes(info);
    return result;
}

int main()
try {
    auto pattern = (fs::temp_directory_path() / "mdm-publish-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        return 1;
    const fs::path directory(pattern);
    struct Cleanup {
        const fs::path &path;
        ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{directory};
    const auto input = directory / "input.mzt";
    const auto expected = directory / "expected.mzt";
    const auto output = directory / "output.mzt";
    {
        std::ofstream file(input, std::ios::binary);
        DocumentWriter writer(file, Carrier::Mzt);
        writer.add(RecordKind::Header, buildTwinRecord(
            "{\"header\":{\"format\":\"mzt\",\"version\":1,\"draft\":6,\"profile\":\"private\","
            "\"playlist\":\"playlist_00000000000000000000000001\","
            "\"revision\":\"revision_00000000000000000000000001\",\"kind\":\"playlist\"}}\n"));
        writer.add(RecordKind::Recording, buildTwinRecord(
            "{\"recording\":{\"id\":\"recording_00000000000000000000000001\",\"title\":\"Song\"}}\n"));
        writer.add(RecordKind::Occurrence, buildTwinRecord(
            "{\"occurrence\":{\"id\":\"occurrence_00000000000000000000000001\","
            "\"recording\":\"recording_00000000000000000000000001\","
            "\"status\":\"resolved\",\"display\":{}}}\n"));
        (void)writer.finish();
    }
    const auto contents = [](const fs::path &path) {
        std::ifstream file(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    (void)projectSharingDocument(input, expected);

    sharedDrive = true;
    (void)projectSharingDocument(input, output);
    if (contents(output).empty() || contents(output) != contents(expected))
        return 2;
    try {
        (void)projectSharingDocument(input, output);
        return 3;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "OUTPUT-EXISTS")
            throw;
    }
    if (contents(output) != contents(expected))
        return 4;
    return std::distance(fs::directory_iterator(directory), {}) == 3 ? 0 : 5;
} catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 6;
}
