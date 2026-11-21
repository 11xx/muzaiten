#pragma once

#include "db/Database.h"
#include "domain/DomainCommands.h"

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
bool flag(const CoreStore &core, const Track &track, RadioAnnotation key);
RadioCandidateRow candidateRow(const File &file);
}
