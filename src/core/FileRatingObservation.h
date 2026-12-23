#pragma once

#include "core/MetadataBlob.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace muzaiten {

// Presence is independent of the number and validity of captured values.
struct FileRatingFields {
    std::optional<std::vector<std::string>> rating, fmps;
    bool operator==(const FileRatingFields &) const = default;
};

struct FileRatingObservation {
    enum class State { Missing, Exact, Invalid, Unsupported, Ambiguous, Scoped };

    FileRatingFields fields;
    State state;
    std::optional<int> value;
    std::optional<std::uint32_t> stream = {};
};

[[nodiscard]] FileRatingObservation observeFileRating(const MetadataBlob::FullMetadata &metadata);
[[nodiscard]] FileRatingObservation observeRatingFields(FileRatingFields fields);

}
