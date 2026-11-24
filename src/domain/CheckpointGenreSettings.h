#pragma once

#include "domain/CoreSql.h"

namespace muzaiten::domain::detail {

class PortableStage;

inline constexpr auto checkpointGenreSettingsKind = "org.muzaiten.recovery-genre-settings/1";

std::optional<GenreSettings> readGenreSettings(const Database &db);
QString editGenreSettings(const Database &db, const GenreSettingsEdit &edit);
void boundGenreSettingsEdit(const GenreSettingsEdit &edit);
std::optional<musicdata::Value> checkpointGenreSettings(const Database &db);
GenreSettings decodeCheckpointGenreSettings(const musicdata::Value &ext);
void restoreCheckpointGenreSettings(const Database &db, const PortableStage &stage,
    const std::function<bool()> &cancelled);

}
