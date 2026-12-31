#include "musicdata/TransformRecords.h"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <unistd.h>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

int linkError = 0;
unsigned linkCalls = 0;

}

extern "C" int link(const char *, const char *) noexcept
{
    ++linkCalls;
    errno = linkError;
    return -1;
}

int main()
try {
    auto pattern = (fs::temp_directory_path() / "mdm-link-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
        return 1;
    const fs::path directory(pattern);
    struct Cleanup {
        const fs::path &path;
        ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{directory};
    const auto output = directory / "output";
    const auto publish = [&](int error) {
        linkError = error;
        TransformContext context({});
        OutputStage stage(output, context);
        stage.output() << "contents";
        stage.publish();
    };
    for (const int error : {EPERM, EOPNOTSUPP, EXDEV, ENOSYS}) {
        publish(error);
        std::ifstream file(output, std::ios::binary);
        if (std::string(std::istreambuf_iterator<char>(file), {}) != "contents")
            return 2;
        fs::remove(output);
    }
    // Any other error is a failure of the destination and must not create it.
    try {
        publish(EACCES);
        return 3;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "TRANSFORM-IO")
            throw;
    }
    // A stage that others were allowed to read in the meantime is not published.
    try {
        TransformContext context({});
        OutputStage stage(output, context);
        stage.output() << "contents";
        for (const auto &entry : fs::directory_iterator(directory)) fs::permissions(entry.path(), fs::perms(0644));
        stage.publish();
        return 6;
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) != "STAGE-REPLACED")
            throw;
    }
    return linkCalls == 5 && fs::is_empty(directory) ? 0 : 4;
} catch (const std::exception &error) {
    std::cerr << std::strerror(linkError) << ": " << error.what() << '\n';
    return 5;
}
