#pragma once

#include <QHash>
#include <QSet>
#include <QString>

#include <optional>
#include <variant>

namespace muzaiten::domain {

struct GenreSettings {
    QHash<QString, QString> aliases;
    QSet<QString> ignored;

    bool operator==(const GenreSettings &) const = default;
};

struct EditGenreAlias {
    QString alias;
    std::optional<QString> canonical;
    QString previousAlias = {};
};

struct EditIgnoredRadioGenre {
    QString genre;
    bool ignored;
    bool resolveAlias;
};

using GenreSettingsEdit = std::variant<EditGenreAlias, EditIgnoredRadioGenre>;

}
