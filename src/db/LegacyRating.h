#pragma once

#include "core/Rating.h"

#include <string_view>

namespace LegacyRating {

inline int effective(int scanned, bool hasUser, int user, std::string_view status)
{
    const bool overlay = status == "pending" || status == "failed"
        || status == "blocked_no_writable_path";
    if (overlay && hasUser) return user;
    return scanned >= 0 ? scanned : (hasUser ? user : Rating::unset);
}

}
