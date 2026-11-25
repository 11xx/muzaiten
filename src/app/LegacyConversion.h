#pragma once

#include "app/LegacySource.h"
#include "app/StoreFile.h"
#include "domain/LegacyPreparation.h"
#include "domain/CoreStore.h"

namespace muzaiten::domain::detail { class Database; }

namespace LegacySource {

muzaiten::domain::LegacyPreparedRecords convert(const Capture &source,
    const muzaiten::domain::LegacyPreparation &request, const CaptureOptions &options);
void visitPlaylistMatches(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const CaptureOptions &options, std::string_view origin, std::string_view sourceGeneration,
    const muzaiten::domain::LegacyMatchVisitor &visit);
void verifyMedia(const muzaiten::domain::LegacyPreparation &request, const QString &digest,
    const CaptureOptions &options);
void copyLibraryScope(const Capture &source, const QString &runtimeLibrary, bool ordinaryInstallation,
    const CaptureOptions &options);
void copyInstallationSettings(const Capture &source, const QString &runtimeState, const CaptureOptions &options);
void retainPlaybackWitnesses(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const AppPaths::Profile &runtime, const CaptureOptions &options);
void stageDeliveryContinuity(const Capture &source, const muzaiten::domain::LegacyPreparation &request,
    const QString &runtimeLibrary, const StoreFile &delivery, const CaptureOptions &options);

class PlaybackWitnesses {
public:
    explicit PlaybackWitnesses(const muzaiten::domain::CorePath &path);
    ~PlaybackWitnesses();
    bool visitOriginal(muzaiten::domain::CoreStore &core, std::string_view recording, std::string_view file,
        const std::optional<std::vector<std::string>> &roots,
        const std::function<void(const muzaiten::domain::LocalDirectoryFile &)> &visit);

private:
    const muzaiten::domain::CorePath &m_path;
    bool m_opened = false;
    std::unique_ptr<muzaiten::domain::detail::Database> m_witnesses;
};

}
