#pragma once

#include "domain/CheckpointRestore.h"
#include "domain/CoreSql.h"

#include <string>

namespace muzaiten::domain::detail {

class PortableStage;

inline constexpr auto checkpointGenreSettingsKind = "org.muzaiten.recovery-genre-settings/1";

std::optional<GenreSettings> readGenreSettings(const Database &db);
std::string editGenreSettings(const Database &db, const GenreSettingsEdit &edit);
void boundGenreSettingsEdit(const GenreSettingsEdit &edit);
std::optional<musicdata::Value> checkpointGenreSettings(const Database &db);
GenreSettings decodeCheckpointGenreSettings(const musicdata::Value &ext);
struct GenreRecoveryChoice {
    RestoreGenreCuration disposition;
    std::optional<GenreSettings> settings;
};

GenreRecoveryChoice selectCheckpointGenreSettings(const PortableStage &stage, const Database *prior,
    const std::function<bool()> &cancelled);
void installCheckpointGenreSettings(const Database &db, const GenreRecoveryChoice &choice);

}
