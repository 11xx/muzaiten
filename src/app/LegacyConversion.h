#pragma once

#include "app/LegacySource.h"
#include "domain/LegacyPreparation.h"

namespace LegacySource {

muzaiten::domain::LegacyPreparedRecords convert(const Capture &source,
    const muzaiten::domain::LegacyPreparation &request, const CaptureOptions &options);
void verifyMedia(const muzaiten::domain::LegacyPreparation &request, const QString &digest,
    const CaptureOptions &options);
void copyLibraryScope(const Capture &source, const QString &runtimeLibrary, const CaptureOptions &options);

}
