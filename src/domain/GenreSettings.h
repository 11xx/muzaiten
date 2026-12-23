#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace muzaiten::domain {

struct GenreSettings {
    std::unordered_map<std::string, std::string> aliases;
    std::unordered_set<std::string> ignored;

    bool operator==(const GenreSettings &) const = default;
};

struct EditGenreAlias {
    std::string alias;
    std::optional<std::string> canonical;
    std::string previousAlias = {};
};

struct EditIgnoredRadioGenre {
    std::string genre;
    bool ignored;
    bool resolveAlias;
};

using GenreSettingsEdit = std::variant<EditGenreAlias, EditIgnoredRadioGenre>;

}
