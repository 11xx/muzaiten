#pragma once

#include "reco/RadioProfile.h"

#include <cstddef>
#include <string>
#include <string_view>

namespace RadioProfileExchange {

inline constexpr std::ptrdiff_t MaximumBytes = 64 * 1024;
inline constexpr std::ptrdiff_t MaximumNameLength = 200;

std::string originName(RadioProfile::Origin origin);
std::string contentsDescription();
bool encode(const RadioProfile &profile, bool allowLearned, std::string *bytes, std::string *error);
bool parse(std::string_view bytes, RadioProfile *profile, std::string *error);
bool read(const std::string &path, RadioProfile *profile, std::string *error);
bool write(const std::string &path, const RadioProfile &profile, bool allowLearned, bool replace, std::string *error);

} // namespace RadioProfileExchange
