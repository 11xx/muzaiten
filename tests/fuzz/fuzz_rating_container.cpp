#include "FuzzTarget.h"

#include "scanner/FileRatingContainer.h"

#include <array>
#include <sys/mman.h>
#include <unistd.h>

// The first byte picks the container and whether the rating is replaced. The
// result is what a real music file would be replaced with.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    using muzaiten::FileRatingFields;
    using namespace muzaiten::scanner::detail;
    if (size == 0) return 0;
    constexpr std::array<std::string_view, 3> extensions{"flac", "mp3", "opus"};
    const std::string_view extension = extensions[data[0] % extensions.size()];
    const std::string_view body = fuzz::text(data + 1, size - 1);

    const auto file = [](std::string_view bytes) {
        const int fd = memfd_create("fuzz", MFD_CLOEXEC);
        fuzz::require(fd >= 0 && write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size())
            && lseek(fd, 0, SEEK_SET) == 0, "a private file can be written");
        return fd;
    };
    const auto inspect = [](int fd, std::string_view type, const FileRatingFields *replacement) {
        RawFdReader reader(fd);
        return readRatingContainer(reader, type, true, replacement);
    };

    const int source = file(body);
    const FileRatingFields wanted{.rating = std::vector<std::string>{"80"}, .fmps = std::vector<std::string>{"0.8"}};
    const auto original = inspect(source, extension, nullptr);
    if (original) {
        fuzz::require(body.starts_with(original->original), "the header is the start of the file");
        const auto edited = inspect(source, extension, &wanted);
        if (edited) {
            fuzz::require(edited->preserved == original->preserved, "an edit names the same other tags");
            const int target = file(edited->replacement + std::string(body.substr(edited->original.size())));
            const auto reread = inspect(target, extension, nullptr);
            fuzz::require(reread.has_value(), "an edited file can be read again");
            fuzz::require(reread->fields == wanted, "the new rating is the one asked for");
            fuzz::require(reread->preserved == original->preserved, "every other tag is unchanged");
            close(target);
        }
    }
    close(source);
    return 0;
}
