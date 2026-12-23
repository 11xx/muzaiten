#pragma once

#include "native/JsonFwd.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

// Local scalar exchange belongs to the feature-store writer, never app readers.
namespace FeaturesPack {

inline constexpr std::int64_t MaximumBytes = 64 * 1024 * 1024;
// Shortest valid record line: one-character tokens, zero scalars, and newline.
inline constexpr std::int64_t MinimumRecordBytes = 315;
inline constexpr int MaximumRecords = static_cast<int>(MaximumBytes / MinimumRecordBytes);
inline constexpr std::int64_t MaximumLineBytes = 16 * 1024;

class Error final : public std::runtime_error {
public:
    Error(int code, const std::string &message);
    int code() const { return m_code; }

private:
    int m_code;
};

std::string contentsDescription();
muzaiten::native::Json run(std::vector<std::string> arguments);

} // namespace FeaturesPack
