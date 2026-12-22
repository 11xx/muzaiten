#include "scanner/LibraryScanner.h"
#include "core/AudioExtensions.h"
#include "core/MediaRef.h"

#include "scanner/TagReader.h"

#include <QSet>

#include <filesystem>
#include <string>
#include <unistd.h>

namespace {

QString lowerSuffix(const QString &path)
{
    const QByteArray bytes = path.toUtf8();
    const std::string name = std::filesystem::path(
                                 std::string(bytes.constData(), static_cast<std::size_t>(bytes.size())))
                                 .filename()
                                 .string();
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos) {
        return {};
    }
    return QString::fromUtf8(name.data() + dot + 1, static_cast<qsizetype>(name.size() - dot - 1)).toLower();
}

} // namespace

LibraryScanner::LibraryScanner(QObject *parent)
    : QObject(parent)
{
}

QVector<Track> LibraryScanner::scan(const QString &rootPath) const
{
    QVector<Track> tracks;
    if (isExtensionMedia(rootPath)) return tracks;
    const QByteArray rootBytes = rootPath.toUtf8();
    const std::filesystem::path rawRoot(
        std::string(rootBytes.constData(), static_cast<std::size_t>(rootBytes.size())));
    std::error_code ec;
    const std::filesystem::file_status rootStatus = std::filesystem::symlink_status(rawRoot, ec);
    if (ec || !std::filesystem::is_directory(rootStatus) || std::filesystem::is_symlink(rootStatus)) {
        return tracks;
    }
    const std::filesystem::path absRoot = std::filesystem::absolute(rawRoot, ec);
    if (ec) {
        return tracks;
    }

    TagReader reader;
    std::filesystem::recursive_directory_iterator it(
        absRoot, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        const std::filesystem::file_status st = it->symlink_status(entryEc);
        if (entryEc || std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
            continue;
        }
        const std::string nativePath = it->path().string();
        if (::access(nativePath.c_str(), R_OK) != 0) {
            continue;
        }
        const QString path = QString::fromUtf8(nativePath.data(), static_cast<qsizetype>(nativePath.size()));
        if (!isSupportedAudioFile(path)) {
            continue;
        }
        tracks.push_back(reader.read(path));
    }
    return tracks;
}

// Audio-only extensions. MP4-family audio enters through m4a/m4b; bare .mp4 is
// excluded because nothing downstream tells an audio stream from a video one,
// so admitting it would file movies as library tracks.
const QSet<QString> &LibraryScanner::supportedAudioExtensions()
{
    static const QSet<QString> extensions = [] {
        QSet<QString> result;
        result.reserve(static_cast<qsizetype>(muzaiten::kSupportedAudioExtensions.size()));
        for (const auto ext : muzaiten::kSupportedAudioExtensions) {
            result.insert(QString::fromLatin1(ext.data(), static_cast<qsizetype>(ext.size())));
        }
        return result;
    }();
    return extensions;
}

bool LibraryScanner::isSupportedAudioFile(const QString &path)
{
    return !isExtensionMedia(path) && supportedAudioExtensions().contains(lowerSuffix(path));
}

