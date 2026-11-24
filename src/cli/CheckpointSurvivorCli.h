#pragma once

#include <QStringList>
#include <filesystem>

int runCheckpointSurvivor(const QStringList &args, const std::filesystem::path &checkpointDir);
