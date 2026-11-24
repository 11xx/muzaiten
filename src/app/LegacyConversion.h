#pragma once

#include "app/LegacySource.h"
#include "app/StoreFile.h"
#include "domain/LegacyPreparation.h"

namespace LegacySource {

muzaiten::domain::LegacyPreparedRecords convert(const Capture &source,
    const muzaiten::domain::LegacyPreparation &request, const CaptureOptions &options);
void verifyMedia(const muzaiten::domain::LegacyPreparation &request, const QString &digest,
    const CaptureOptions &options);
void copyLibraryScope(const Capture &source, const QString &runtimeLibrary, bool ordinaryInstallation,
    const CaptureOptions &options);
void copyInstallationSettings(const Capture &source, const QString &runtimeState, const CaptureOptions &options);
void stageDeliveryContinuity(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const QString &runtimeLibrary, const StoreFile &delivery, const CaptureOptions &options);

}
