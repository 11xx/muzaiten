#include "playlist/PlaylistParseWorker.h"

#include "core/PlainText.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool exceedsTextLimit(std::string_view text)
{
    const auto chars = static_cast<std::ptrdiff_t>(muzaiten::native::countUtf8CodePoints(text));
    if (chars > PlaylistParseWorker::maximumCharacters) {
        return true;
    }
    const auto newlines = static_cast<std::ptrdiff_t>(std::count(text.begin(), text.end(), '\n'));
    return newlines >= PlaylistParseWorker::maximumLines;
}

std::string normalizeCrlf(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') {
            continue;
        }
        out.push_back(raw[i]);
    }
    return out;
}

PlaylistImportParseResult parseSnapshot(const std::string &text, PlaylistImport::Format format,
                                        const PlaylistImportCancellation &cancelled)
{
    PlaylistImportParseResult result;
    if (exceedsTextLimit(text)) {
        result.error = PlaylistParseWorker::limitError();
        return result;
    }
    result.format = format == PlaylistImport::Format::Auto ? PlaylistImport::detectFormat(text)
                                                           : format;
    result.entries = PlaylistImport::parse(text, result.format, &result.header, cancelled.get());
    if (std::ssize(result.entries) > PlaylistParseWorker::maximumEntries) {
        result = {};
        result.error = PlaylistParseWorker::limitError();
    }
    return result;
}

} // namespace

std::string PlaylistParseWorker::limitError()
{
    return "Playlist is too large: split it into files of at most 4 MiB, "
           "25,000 text lines and 10,000 entries.";
}

void PlaylistParseWorker::readFile(std::uint64_t generation, const std::string &path,
                                   const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        fileRead(generation, {}, {}, std::string(std::strerror(errno)));
        return;
    }
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        fileRead(generation, {}, {}, std::string(std::strerror(errno)));
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        fileRead(generation, {}, {}, std::string(std::strerror(EISDIR)));
        return;
    }
    if (S_ISREG(st.st_mode) && st.st_size > maximumBytes) {
        fileRead(generation, {}, {}, limitError());
        return;
    }

    std::string bytes;
    char buf[64 * 1024];
    for (;;) {
        if (cancelled->load(std::memory_order_relaxed)) {
            return;
        }
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            fileRead(generation, {}, {}, std::string(std::strerror(errno)));
            return;
        }
        if (n == 0) {
            break;
        }
        bytes.append(buf, static_cast<std::size_t>(n));
        if (std::ssize(bytes) > maximumBytes) {
            fileRead(generation, {}, {}, limitError());
            return;
        }
    }
    if (!cancelled->load(std::memory_order_relaxed)) {
        // Match text-mode CRLF normalization before handing text to the UI and parser.
        const std::string text = normalizeCrlf(bytes);
        bytes.clear();
        if (exceedsTextLimit(text)) {
            fileRead(generation, {}, {}, limitError());
            return;
        }
        const std::string editorText = PlainText::normalize(text);
        auto result = parseSnapshot(editorText, PlaylistImport::formatForPath(path), cancelled);
        if (!cancelled->load(std::memory_order_relaxed)) {
            const std::string error = result.error;
            fileRead(generation, text, std::move(result), error);
        }
    }
}

void PlaylistParseWorker::parseText(std::uint64_t generation, const std::string &text,
                                    const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    auto result = parseSnapshot(text, PlaylistImport::Format::Auto, cancelled);
    if (!cancelled->load(std::memory_order_relaxed)) {
        parsed(generation, std::move(result));
    }
}
