#pragma once

#include <string>

struct TagRatingWriteResult {
    bool ok = false;
    std::string error;
};

class TagRatingWriter final {
public:
    TagRatingWriteResult writeRating(const std::string &path, int rating0To100) const;
};
