#include "reco/TasteProfile.h"
#include "reco/GenreCuration.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "native/Crypto.h"
#include "projections/CatalogueSnapshot.h"
#include "reco/TrackScorer.h"
#include "reco/SelectedRadioLibrary.h"

#include <filesystem>
#include <system_error>

namespace TasteProfiles {

bool fromLibrary(const StoreFile &libraryFile, const QString &featuresPath, bool optIn,
                 bool includeDecades, TasteProfile *profile, QString *error, const muzaiten::domain::CorePath *selected)
{
    if (!optIn) {
        *error = QStringLiteral("Taste export requires explicit opt-in on every invocation: --opt-in.");
        return false;
    }
    QVector<TrackScorer::Candidate> tracks;
    return libraryCandidates(libraryFile, featuresPath, &tracks, error, selected)
        && aggregate(tracks, optIn, includeDecades, profile, error);
}

bool libraryCandidates(const StoreFile &libraryFile, const QString &featuresPath,
                       QVector<TrackScorer::Candidate> *candidates, QString *error, const muzaiten::domain::CorePath *selected)
{
    const QByteArray libUtf8 = libraryFile.path().toUtf8();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(
            std::filesystem::path(std::string(libUtf8.constData(), static_cast<std::size_t>(libUtf8.size()))), ec)) {
        *error = QStringLiteral("No local library is available for taste export.");
        return false;
    }
    QVector<TrackScorer::Candidate> &tracks = *candidates;
    tracks.clear();
    FeatureStore rawFeatures(featuresPath);
    std::unique_ptr<FeatureStore> selectedFeatures;
    {
        Database library(QStringLiteral("taste-export-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
        const auto unreadable = [error](const QString &reason) {
            *error = QStringLiteral("Could not read taste aggregates from the local library: %1.").arg(reason);
            return false;
        };
        if (!library.openReadOnly(libraryFile.path())) {
            return unreadable(library.lastError());
        }
        QVector<RadioCandidateRow> rows;
        QSet<QString> noLearn;
        muzaiten::domain::GenreSettings settings;
        if (selected) {
            auto core = SelectedRadioLibrary::CoreStore::open(*selected);
            if (!core) return unreadable(QString::fromStdString(core.error().detail));
            auto selectedSettings = core->genreSettings();
            if (!selectedSettings) return unreadable(QString::fromStdString(selectedSettings.error().detail));
            settings = std::move(*selectedSettings);

            auto handle = SelectedRadioLibrary::openSnapshot(*core, library, *selected, /*allowCompile=*/true);
            if (!handle) return unreadable(QString::fromStdString(handle.error().detail));
            if (handle->snapshot && !handle->hasBridged) {
                using namespace muzaiten::projections;
                const auto &snap = *handle->snapshot;
                const CatalogueDelta *delta = handle->delta.get();
                const bool hasDelta = delta != nullptr && !delta->isEmpty();
                const auto packedTracks = snap.tracks();
                rows.reserve(static_cast<qsizetype>(packedTracks.size()));
                for (std::size_t i = 0; i < packedTracks.size(); ++i) {
                    const PackedTrack &tr = packedTracks[i];
                    if ((tr.flags & TrackFlagMpd) || !(tr.flags & TrackFlagSupportedAudio)
                        || (tr.flags & TrackFlagHasScanError) || !(tr.flags & TrackFlagHasLocalFile)
                        || !(tr.flags & TrackFlagHasLocalCatalogue)) {
                        continue;
                    }
                    if (i > 0 && tr.path == packedTracks[i - 1].path) continue;
                    const auto idx = static_cast<std::uint32_t>(i);
                    bool trackNoLearn = (tr.flags & TrackFlagNoLearn) != 0;
                    if (hasDelta) {
                        bool never = false, pin = false;
                        snap.resolveCanonicalRadioFlags(idx, delta, never, trackNoLearn, pin);
                    }
                    if (!trackNoLearn) {
                        rows.push_back(SelectedRadioLibrary::candidateRow(snap, idx, delta));
                    }
                }
                selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, snap);
            } else {
                auto files = SelectedRadioLibrary::read(*core, library, selected);
                if (!files) return unreadable(QString::fromStdString(files.error().detail));
                selectedFeatures = SelectedRadioLibrary::analysis(rawFeatures, *files);
                rows.reserve(files->size());
                for (const auto &file : *files) {
                    if (!file.canonicalNoLearn && !file.noLearn) {
                        rows.push_back(SelectedRadioLibrary::candidateRow(file));
                    }
                }
            }
        } else {
            QString reason;
            if (!library.libraryRadioRows(&rows, &reason)) return unreadable(reason);
            noLearn = library.flaggedPaths(Database::TrackFlag::NoLearn);
            settings = GenreCuration::legacySettings(library);
        }
        const auto &[aliases, ignored] = settings;
        tracks.reserve(rows.size());
        for (const RadioCandidateRow &row : rows) {
            if (noLearn.contains(row.path)) {
                continue;
            }
            TrackScorer::Candidate track;
            track.path = row.path;
            track.songKey = FoldKey::songKey(row.mbRecordingId, row.artistName, row.title);
            track.year = row.year;
            for (const QString &raw : row.genresFolded) {
                const QString genre = GenreTags::canonical(GenreTags::folded(raw), aliases);
                if (!ignored.contains(genre) && !GenreTags::isNonGenre(genre)) {
                    track.genresFolded.append(genre);
                }
            }
            tracks.append(track);
        }
    }
    const auto &features = selectedFeatures ? *selectedFeatures : rawFeatures;
    const auto groups = features.contentGroupsForSongIdentity();
    QSet<qint64> uniqueGroups;
    uniqueGroups.reserve(tracks.size());
    for (const auto &track : tracks) {
        const qint64 group = groups.value(track.path, -1);
        if (group >= 0) uniqueGroups.insert(group);
    }
    const auto scalarsByGroup = features.scalarsForGroups(uniqueGroups.values());
    for (auto &track : tracks) {
        const qint64 group = groups.value(track.path, -1);
        track.contentGroupId = group;
        if (group < 0) {
            continue;
        }
        const FeatureStore::Scalars scalars = scalarsByGroup.value(group);
        if (scalars.valid) {
            track.tempoBpm = scalars.tempoBpm;
            track.energy = scalars.energy;
        }
    }
    return true;
}

} // namespace TasteProfiles
