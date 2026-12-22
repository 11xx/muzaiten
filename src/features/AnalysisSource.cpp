#include "features/AnalysisSource.h"

#include "core/StereoWave.h"
#include "features/Sha256Stream.h"

#include "native/ScopeGuard.h"
#include <QStringList>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <utility>
#include <unistd.h>

namespace AnalysisSource {

QString version(const ScanReadWitness &witness)
{
    if (!witness.signature.mtimeNanoseconds.has_value()) {
        return {};
    }
    return QStringList{QString::number(witness.signature.size), QString::number(witness.signature.mtimeSeconds),
        QString::number(*witness.signature.mtimeNanoseconds), QString::number(witness.device),
        QString::number(witness.inode), QString::number(witness.ctimeSeconds), QString::number(witness.ctimeNanoseconds)}
        .join(u':');
}

bool versionMatchesPersisted(std::string_view stored, std::string_view live) noexcept
{
    if (stored.empty() || live.empty()) return false;
    if (stored == live) return true;
    const auto split = [](std::string_view text, std::array<std::string_view, 7> &parts) -> bool {
        std::size_t start = 0;
        for (std::size_t i = 0; i < 7; ++i) {
            const std::size_t sep = text.find(':', start);
            if (i < 6 ? sep == std::string_view::npos : sep != std::string_view::npos) return false;
            const std::size_t end = (i < 6) ? sep : text.size();
            if (end <= start) return false;
            parts[i] = text.substr(start, end - start);
            start = sep + 1;
        }
        return true;
    };
    std::array<std::string_view, 7> a{}, b{};
    if (!split(stored, a) || !split(live, b)) return false;
    for (std::size_t i = 0; i < 7; ++i) {
        if (i == 3) continue;
        if (a[i] != b[i]) return false;
    }
    return muzaiten::fs_identity::deviceStringsMatchPersisted(a[3], b[3]);
}

bool versionMatchesPersisted(const QString &stored, const QString &live)
{
    if (stored.isEmpty() || live.isEmpty()) return false;
    if (stored == live) return true;
    const QByteArray a = stored.toUtf8();
    const QByteArray b = live.toUtf8();
    return versionMatchesPersisted(
        std::string_view(a.constData(), static_cast<std::size_t>(a.size())),
        std::string_view(b.constData(), static_cast<std::size_t>(b.size())));
}

std::optional<ScanReadWitness> observe(const QString &path)
{
    return scanPathWitness(path.toUtf8().toStdString());
}

QString contentKey(const QString &path, const ScanReadWitness &expected, qint64 &budget)
{
    const auto size = expected.signature.size;
    if (size <= 0 || size > maxFileBytes || size > budget) return {};
    const QByteArray encodedPath = path.toUtf8();
    const int fd = open(encodedPath.constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    const auto closeFd = muzaiten::native::makeScopeGuard([fd] { close(fd); });
    const auto current = [fd] {
        struct stat info {};
        return fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    };
    if (current() != expected) return {};

    const auto read = [&](std::uint64_t offset, std::span<char> bytes) {
        while (!bytes.empty()) {
            if (std::cmp_greater(bytes.size(), budget)) return false;
            const auto count = pread(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return false;
            budget -= count;
            offset += static_cast<std::uint64_t>(count);
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
        return true;
    };

    const auto stereo = StereoWave::payload(static_cast<std::uint64_t>(size), read);
    const quint64 offset = stereo ? stereo->offset : 0;
    quint64 remaining = stereo ? stereo->bytes : static_cast<quint64>(size);
    quint64 position = offset;
    muzaiten::features::Sha256Stream hash;
    std::array<char, 64 * 1024> buffer;
    while (remaining) {
        const auto count = std::min<quint64>(remaining, buffer.size());
        if (!read(position, std::span(buffer).first(count))) return {};
        hash.update(buffer.data(), static_cast<std::size_t>(count));
        position += count;
        remaining -= count;
    }
    if (current() != expected || observe(path) != expected) return {};
    const auto digest = QString::fromStdString(hash.finalizeHex());
    return stereo ? QStringLiteral("wave-stereo-pcm16/1:%1:%2:%3").arg(stereo->rate).arg(stereo->bytes / 4).arg(digest)
                  : QStringLiteral("file-sha256/1:") + digest;
}

}
