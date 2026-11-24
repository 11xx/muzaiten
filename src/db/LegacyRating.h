#pragma once

#include "core/Rating.h"

#include <QString>

namespace LegacyRating {

inline int effective(int scanned, bool hasUser, int user, const QString &status)
{
    const bool overlay = status == QStringLiteral("pending") || status == QStringLiteral("failed")
        || status == QStringLiteral("blocked_no_writable_path");
    if (overlay && hasUser) return user;
    return scanned >= 0 ? scanned : (hasUser ? user : Rating::unset);
}

}
