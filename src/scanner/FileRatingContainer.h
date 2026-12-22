#pragma once

#include "core/FileRatingObservation.h"

#include <QByteArray>
#include <QByteArrayView>
#include <QStringView>

#include <array>
#include <cstdint>

namespace muzaiten::scanner::detail {

enum class RatingLayoutError { Unsupported, Malformed, TooLarge, Io };

class RawFdReader {
public:
    explicit RawFdReader(int fd = -1);

    [[nodiscard]] bool isValid() const noexcept { return m_fd >= 0; }
    [[nodiscard]] int handle() const noexcept { return m_fd; }
    [[nodiscard]] qint64 size() const noexcept { return m_size; }
    [[nodiscard]] qint64 pos() const noexcept { return m_pos; }
    [[nodiscard]] bool atEnd() const noexcept { return m_pos >= m_size; }

    bool seek(qint64 pos) noexcept;
    [[nodiscard]] QByteArray read(qint64 maxBytes);
    [[nodiscard]] qint64 readInto(char *buffer, qint64 maxBytes);
    [[nodiscard]] QByteArray peek(qint64 maxBytes) const;

private:
    int m_fd = -1;
    qint64 m_size = 0;
    qint64 m_pos = 0;
};

class Sha256Stream {
public:
    Sha256Stream();
    void addData(QByteArrayView data);
    [[nodiscard]] QByteArray result();

private:
    alignas(8) std::array<std::uint8_t, 128> m_state{};
};

struct RatingContainerHeader {
    FileRatingFields fields;
    QByteArray original, preserved, replacement;
    struct OggTail {
        quint32 serial, nextPage;
    };
    std::optional<OggTail> ogg;
};

// Inspection stops at the end of the tag headers. A mirror also requests
// their raw bytes and the normalized non-rating prefix.
[[nodiscard]] std::expected<RatingContainerHeader, RatingLayoutError> readRatingContainer(
    RawFdReader &file, QStringView extension, bool rawWitness, const FileRatingFields *replacement = nullptr);

// Walk only page headers and lacing tables, at the given tail offset.
[[nodiscard]] bool coversOggFile(const RawFdReader &file, const RatingContainerHeader::OggTail &tail);

// Consume the entire remaining stream. A caller may hash it and write it to
// a fresh staging file in the same pass.
[[nodiscard]] std::expected<void, RatingLayoutError> streamRatingTail(RawFdReader &file,
    const RatingContainerHeader &header, Sha256Stream &whole, Sha256Stream &preserved,
    int outputFd = -1);

}
