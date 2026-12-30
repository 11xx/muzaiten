#pragma once

#include <string>
#include <string_view>

// Starts the name of the copy that replaces a song once its rating is saved.
// Scans skip these names, because TagLib needs the copy to keep the song's
// extension and an interrupted save can leave one behind.
inline constexpr std::string_view kTagRatingCopyPrefix = ".muzaiten-tag-";

struct TagRatingWriteResult {
    bool ok = false;
    std::string error;
};

class TagRatingWriter final {
public:
    TagRatingWriteResult writeRating(const std::string &path, int rating0To100) const;
};
