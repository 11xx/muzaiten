#pragma once

#include "core/MetadataBlob.h"

#include <optional>

namespace muzaiten {

// Presence is independent of the number and validity of captured values.
struct FileRatingFields {
    std::optional<QStringList> rating, fmps;
    bool operator==(const FileRatingFields &) const = default;
};

struct FileRatingObservation {
    enum class State { Missing, Exact, Invalid, Unsupported, Ambiguous };

    FileRatingFields fields;
    State state;
    std::optional<int> value;
};

[[nodiscard]] FileRatingObservation observeFileRating(const MetadataBlob::FullMetadata &metadata);
[[nodiscard]] FileRatingObservation observeRatingFields(FileRatingFields fields);

}
