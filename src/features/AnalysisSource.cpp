#include "features/AnalysisSource.h"

#include "core/StereoWave.h"
#include "features/Sha256Stream.h"
#include "native/ScopeGuard.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

namespace AnalysisSource {

std::string version(const ScanReadWitness &witness)
{
    if (!witness.signature.mtimeNanoseconds.has_value()) {
        return {};
    }
    return std::to_string(witness.signature.size) + ":"
        + std::to_string(witness.signature.mtimeSeconds) + ":"
        + std::to_string(*witness.signature.mtimeNanoseconds) + ":"
        + std::to_string(witness.device) + ":"
        + std::to_string(witness.inode) + ":"
        + std::to_string(witness.ctimeSeconds) + ":"
        + std::to_string(witness.ctimeNanoseconds);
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

std::optional<ScanReadWitness> observe(const std::string &path)
{
    return scanPathWitness(path);
}

std::string contentKey(const std::string &path, const ScanReadWitness &expected, std::int64_t &budget)
{
    const auto size = expected.signature.size;
    if (size <= 0 || size > maxFileBytes || size > budget) return {};
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return {};
    const auto closeFd = muzaiten::native::makeScopeGuard([fd] { ::close(fd); });
    const auto current = [fd] {
        struct stat info {};
        return ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    };
    if (current() != expected) return {};

    const auto read = [&](std::uint64_t offset, std::span<char> bytes) {
        while (!bytes.empty()) {
            if (std::cmp_greater(bytes.size(), budget)) return false;
            const auto count = ::pread(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return false;
            budget -= count;
            offset += static_cast<std::uint64_t>(count);
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
        return true;
    };

    const auto stereo = StereoWave::payload(static_cast<std::uint64_t>(size), read);
    const std::uint64_t offset = stereo ? stereo->offset : 0;
    std::uint64_t remaining = stereo ? stereo->bytes : static_cast<std::uint64_t>(size);
    std::uint64_t position = offset;
    muzaiten::features::Sha256Stream hash;
    std::array<char, 64 * 1024> buffer;
    while (remaining) {
        const auto count = std::min<std::uint64_t>(remaining, buffer.size());
        if (!read(position, std::span(buffer).first(count))) return {};
        hash.update(buffer.data(), static_cast<std::size_t>(count));
        position += count;
        remaining -= count;
    }
    if (current() != expected || observe(path) != expected) return {};
    const std::string digest = hash.finalizeHex();
    return stereo
        ? ("wave-stereo-pcm16/1:" + std::to_string(stereo->rate) + ":" + std::to_string(stereo->bytes / 4) + ":" + digest)
        : ("file-sha256/1:" + digest);
}

}
