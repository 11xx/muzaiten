#pragma once

#include "core/FileRatingObservation.h"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace muzaiten::scanner::detail {

enum class RatingLayoutError { Unsupported, Malformed, TooLarge, Io };

class RawFdReader {
public:
    explicit RawFdReader(int fd = -1);

    [[nodiscard]] bool isValid() const noexcept { return m_fd >= 0; }
    [[nodiscard]] int handle() const noexcept { return m_fd; }
    [[nodiscard]] std::int64_t size() const noexcept { return m_size; }
    [[nodiscard]] std::int64_t pos() const noexcept { return m_pos; }
    [[nodiscard]] bool atEnd() const noexcept { return m_pos >= m_size; }

    bool seek(std::int64_t pos) noexcept;
    [[nodiscard]] std::string read(std::int64_t maxBytes);
    [[nodiscard]] std::int64_t readInto(char *buffer, std::int64_t maxBytes);
    [[nodiscard]] std::string peek(std::int64_t maxBytes) const;

private:
    int m_fd = -1;
    std::int64_t m_size = 0;
    std::int64_t m_pos = 0;
};

class Sha256Stream {
public:
    Sha256Stream();
    void addData(std::string_view data);
    [[nodiscard]] std::string result();

private:
    alignas(8) std::array<std::uint8_t, 128> m_state{};
};

struct RatingContainerHeader {
    FileRatingFields fields;
    std::string original, preserved, replacement;
    struct OggTail {
        std::uint32_t serial, nextPage;
    };
    std::optional<OggTail> ogg;
};

// Inspection stops at the end of the tag headers. A mirror also requests
// their raw bytes and the normalized non-rating prefix.
[[nodiscard]] std::expected<RatingContainerHeader, RatingLayoutError> readRatingContainer(
    RawFdReader &file, std::string_view extension, bool rawWitness, const FileRatingFields *replacement = nullptr);

// Walk only page headers and lacing tables, at the given tail offset.
[[nodiscard]] bool coversOggFile(const RawFdReader &file, const RatingContainerHeader::OggTail &tail);

// Consume the entire remaining stream. A caller may hash it and write it to
// a fresh staging file in the same pass.
[[nodiscard]] std::expected<void, RatingLayoutError> streamRatingTail(RawFdReader &file,
    const RatingContainerHeader &header, Sha256Stream &whole, Sha256Stream &preserved,
    int outputFd = -1);

}
