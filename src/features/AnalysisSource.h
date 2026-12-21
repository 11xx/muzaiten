#pragma once

#include "core/ScanReadWitness.h"

#include <QString>

#include <string_view>

namespace AnalysisSource {

// A file version is cheap to verify at its original locator. A content key
// also permits exact reuse at another locator or after a supported retag.
QString version(const ScanReadWitness &witness);
bool versionMatchesPersisted(std::string_view stored, std::string_view live) noexcept;
bool versionMatchesPersisted(const QString &stored, const QString &live);
std::optional<ScanReadWitness> observe(const QString &path);

inline constexpr qint64 maxFileBytes = 64 * 1024 * 1024;
QString contentKey(const QString &path, const ScanReadWitness &expected, qint64 &budget);

}
