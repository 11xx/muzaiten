#pragma once

#include "db/Database.h"
#include "domain/DomainCommands.h"
#include "features/FeatureStore.h"

#include <QMap>

namespace SelectedRadioLibrary {
using muzaiten::domain::CoreStore;
using muzaiten::domain::RadioAnnotation;

struct File {
    Track track;
    QStringList foldedGenres, media;
};

using Files = QMap<QString, File>;

muzaiten::domain::CoreResult<Files> read(const CoreStore &core, const Database &config);
muzaiten::domain::CoreResult<std::optional<File>> readFile(const CoreStore &core, const Database &config,
    const QString &path);
std::unique_ptr<FeatureStore> analysis(const FeatureStore &store, const Files &files);
muzaiten::domain::CoreResult<std::string> observedRecording(const CoreStore &core, const Track &track,
    const std::optional<std::vector<std::string>> &roots);
muzaiten::domain::CoreResult<bool> readFlag(const CoreStore &core,
    const muzaiten::domain::CoreInstallation &installation,
    std::string_view subject, RadioAnnotation key);
bool flag(const CoreStore &core, const muzaiten::domain::CoreInstallation &installation,
    std::string_view subject, RadioAnnotation key);
bool flag(const CoreStore &core, const Track &track, RadioAnnotation key);
RadioCandidateRow candidateRow(const File &file);
}
