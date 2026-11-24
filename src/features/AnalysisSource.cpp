#include "features/AnalysisSource.h"

#include "core/StereoWave.h"

#include <QCryptographicHash>
#include <QFile>
#include <QScopeGuard>
#include <QStringList>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <utility>
#include <unistd.h>

namespace AnalysisSource {

QString version(const ScanReadWitness &witness)
{
    return QStringList{QString::number(witness.signature.size), QString::number(witness.signature.mtimeSeconds),
        QString::number(witness.signature.mtimeNanoseconds.value()), QString::number(witness.device),
        QString::number(witness.inode), QString::number(witness.ctimeSeconds), QString::number(witness.ctimeNanoseconds)}
        .join(u':');
}

std::optional<ScanReadWitness> observe(const QString &path)
{
    return scanPathWitness(QFile::encodeName(path).toStdString());
}

QString contentKey(const QString &path, const ScanReadWitness &expected, qint64 &budget)
{
    const auto size = expected.signature.size;
    if (size <= 0 || size > maxFileBytes || size > budget) return {};
    const int fd = open(QFile::encodeName(path).constData(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    const QScopeGuard closeFd([fd] { close(fd); });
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
    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::array<char, 64 * 1024> buffer;
    while (remaining) {
        const auto count = std::min<quint64>(remaining, buffer.size());
        if (!read(position, std::span(buffer).first(count))) return {};
        hash.addData(QByteArrayView(buffer.data(), static_cast<qsizetype>(count)));
        position += count;
        remaining -= count;
    }
    if (current() != expected || observe(path) != expected) return {};
    const auto digest = QString::fromLatin1(hash.result().toHex());
    return stereo ? QStringLiteral("wave-stereo-pcm16/1:%1:%2:%3").arg(stereo->rate).arg(stereo->bytes / 4).arg(digest)
                  : QStringLiteral("file-sha256/1:") + digest;
}

}
