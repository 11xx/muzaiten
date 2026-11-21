#pragma once

#include "core/FileRatingObservation.h"

#include <QByteArray>
#include <QStringView>

class QFile;
class QCryptographicHash;

namespace muzaiten::scanner::detail {

enum class RatingLayoutError { Unsupported, Malformed, TooLarge, Io };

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
    QFile &file, QStringView extension, bool rawWitness, const FileRatingFields *replacement = nullptr);

// Walk only page headers and lacing tables, at the given tail offset.
[[nodiscard]] bool coversOggFile(const QFile &file, const RatingContainerHeader::OggTail &tail);

// Consume the entire remaining stream. A caller may hash it and write it to
// a fresh staging file in the same pass.
[[nodiscard]] std::expected<void, RatingLayoutError> streamRatingTail(QFile &file,
    const RatingContainerHeader &header, QCryptographicHash &whole, QCryptographicHash &preserved,
    QFile *output = nullptr);

}
