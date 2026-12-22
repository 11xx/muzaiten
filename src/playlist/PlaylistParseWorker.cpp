#include "playlist/PlaylistParseWorker.h"

#include "core/PlainText.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool exceedsTextLimit(const QString &text)
{
    return text.size() > PlaylistParseWorker::maximumCharacters
        || text.count(QLatin1Char('\n')) >= PlaylistParseWorker::maximumLines;
}

PlaylistImportParseResult parseSnapshot(const QString &text, PlaylistImport::Format format,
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
    if (result.entries.size() > PlaylistParseWorker::maximumEntries) {
        result = {};
        result.error = PlaylistParseWorker::limitError();
    }
    return result;
}

} // namespace

QString PlaylistParseWorker::limitError()
{
    return QStringLiteral("Playlist is too large: split it into files of at most 4 MiB, "
                          "25,000 text lines and 10,000 entries.");
}

void PlaylistParseWorker::readFile(quint64 generation, const QString &path,
                                   const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    const QByteArray pathBytes = path.toUtf8();
    const std::string pathStr(pathBytes.constData(), static_cast<std::size_t>(pathBytes.size()));
    const int fd = ::open(pathStr.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        emit fileRead(generation, {}, {}, QString::fromUtf8(std::strerror(errno)));
        return;
    }
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } guard{fd};

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        emit fileRead(generation, {}, {}, QString::fromUtf8(std::strerror(errno)));
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        emit fileRead(generation, {}, {}, QString::fromUtf8(std::strerror(EISDIR)));
        return;
    }
    if (S_ISREG(st.st_mode) && st.st_size > maximumBytes) {
        emit fileRead(generation, {}, {}, limitError());
        return;
    }

    QByteArray bytes;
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
            emit fileRead(generation, {}, {}, QString::fromUtf8(std::strerror(errno)));
            return;
        }
        if (n == 0) {
            break;
        }
        bytes.append(buf, static_cast<qsizetype>(n));
        if (bytes.size() > maximumBytes) {
            emit fileRead(generation, {}, {}, limitError());
            return;
        }
    }
    if (!cancelled->load(std::memory_order_relaxed)) {
        // Match text-mode CRLF normalization before handing text to the UI and parser.
        QString text = QString::fromUtf8(bytes);
        bytes.clear();
        text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
        if (exceedsTextLimit(text)) {
            emit fileRead(generation, {}, {}, limitError());
            return;
        }
        const QString editorText = PlainText::normalize(text);
        auto result = parseSnapshot(editorText, PlaylistImport::formatForPath(path), cancelled);
        if (!cancelled->load(std::memory_order_relaxed)) {
            const QString error = result.error;
            emit fileRead(generation, text, std::move(result), error);
        }
    }
}

void PlaylistParseWorker::parseText(quint64 generation, const QString &text,
                                    const PlaylistImportCancellation &cancelled)
{
    if (cancelled->load(std::memory_order_relaxed)) {
        return;
    }
    auto result = parseSnapshot(text, PlaylistImport::Format::Auto, cancelled);
    if (!cancelled->load(std::memory_order_relaxed)) {
        emit parsed(generation, std::move(result));
    }
}
