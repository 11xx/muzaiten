#include "reco/SelectedRadioLibrary.h"

#include "core/GenreTags.h"
#include "db/AsyncStoreWorker.h"
#include "musicdata/ReaderRules.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/LibraryScanner.h"

#include <QDir>
#include <QFileInfo>
#include <QUrl>
#include <algorithm>
#include <utility>

namespace SelectedRadioLibrary {
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {
QString display(std::string_view value)
{
    return QString::fromUtf8(value.data(), value.size());
}

template<class T = int>
T integer(const Value &body, std::string_view key, T missing = 0)
{
    if (const auto *value = get<std::uint64_t>(member(body, key)))
        return std::in_range<T>(*value) ? static_cast<T>(*value) : missing;
    return missing;
}

Track bridgeTrack(const Value &columns, const QString &path, std::string_view file)
{
    const auto text = [&](std::string_view key) { return display(textMember(columns, key)); };
    Track track;
    track.path = path;
    track.filename = QFileInfo(path).fileName();
    track.parentDir = QFileInfo(path).absolutePath();
    track.title = text("title");
    track.artistName = text("artist_name");
    track.albumArtistName = text("album_artist_name");
    track.albumTitle = text("album_title");
    track.date = text("date");
    track.originalDate = text("original_date");
    track.musicBrainz.recordingId = text("musicbrainz_recording_id");
    track.musicBrainz.releaseGroupId = text("musicbrainz_release_group_id");
    track.musicBrainz.releaseId = text("musicbrainz_release_id");
    track.musicBrainz.trackId = text("musicbrainz_track_id");
    track.codec = text("codec");
    track.scanError = text("scan_error");
    track.trackNumber = integer(columns, "track_number");
    track.discNumber = integer(columns, "disc_number");
    track.durationMs = integer<qint64>(columns, "duration_ms");
    track.fileSize = integer<qint64>(columns, "file_size");
    track.fileMtime = integer<qint64>(columns, "file_mtime");
    track.sampleRateHz = integer(columns, "sample_rate_hz");
    track.bitrateKbps = integer(columns, "bitrate_kbps");
    track.channels = integer(columns, "channels");
    track.bitDepth = integer(columns, "bit_depth");
    track.rating0To100 = integer(columns, "rating_0_100", Rating::unset);
    track.effectiveRating0To100 = track.rating0To100;
    track.localFile = LocalFileIdentity{display(file)};
    return track;
}

void setIdentity(Track &track, std::string_view observed, const LocalCatalogueFile::Membership *binding)
{
    LocalCatalogueIdentity identity;
    identity.observedRecording = display(observed);
    identity.recording = binding ? display(binding->recording) : identity.observedRecording;
    identity.canonicalRecording = binding ? display(binding->canonicalRecording) : identity.recording;
    if (binding && binding->source.release) {
        identity.release = display(*binding->source.release);
        identity.slot = display(binding->source.target);
        identity.albumKey = identity.release;
    } else {
        identity.albumKey = track.localFile->id;
    }
    if (binding) {
        for (const auto &link : binding->source.links) identity.sourceLinks.push_back(display(link));
        for (const auto &link : binding->source.playsRecording) identity.playLinks.push_back(display(link));
    }
    track.localCatalogue = std::move(identity);
}

QStringList stringList(const Value *value)
{
    QStringList result;
    for (const auto &item : items(value)) result.push_back(display(asText(item)));
    return result;
}

bool bridgeRowForPath(const Value &columns, const QString &path)
{
    return path == display(textMember(columns, "path")) && textMember(columns, "scan_error").empty()
        && integer(columns, "missing") == 0 && integer(columns, "metadata_scanned") == 1;
}

bool inLibraryRoots(std::string_view native, const std::optional<std::vector<std::string>> &roots)
{
    return !roots || std::ranges::any_of(*roots, [&](const auto &root) {
        return native.starts_with(root == "/" ? root : root + '/');
    });
}
CoreError rejectionError(const AsyncStoreRejection &failure)
{
    CoreErrorCode code = CoreErrorCode::Storage;
    switch (failure.error().kind) {
    case Async::ErrorKind::Busy:
        code = CoreErrorCode::Busy;
        break;
    case Async::ErrorKind::Cancelled:
        code = CoreErrorCode::Cancelled;
        break;
    case Async::ErrorKind::DiskSpace:
    case Async::ErrorKind::BudgetRefused:
        code = CoreErrorCode::ResourceRefused;
        break;
    case Async::ErrorKind::None:
    case Async::ErrorKind::MalformedData:
    case Async::ErrorKind::IoFault:
        code = CoreErrorCode::Storage;
        break;
    }
    return CoreError{code, failure.what()};
}

void applySelectedRating(const CoreStore &core, File &file)
{
    const auto &identity = *file.track.localCatalogue;
    LocalCatalogue::applyLocalRating(core, file.track, identity.recording, {});
    if (!file.track.hasUserRating && identity.observedRecording != identity.recording)
        LocalCatalogue::applyLocalRating(core, file.track, identity.observedRecording, {});
    if (!file.track.hasUserRating) file.track.effectiveRating0To100 = file.track.rating0To100;
}
}

CoreResult<Files> read(const CoreStore &core, const Database &config)
try {
    Files files;
    const auto roots = LocalCatalogue::configuredLocalRoots(config, {});
    std::optional<CoreError> failure;
    const auto fresh = core.visitLocalCatalogue(roots, [&](LocalCatalogueFile file) {
        if (failure) return;
        const auto path = LocalCatalogue::representablePath(file.path);
        if (path.isEmpty() || !LibraryScanner::isSupportedAudioFile(path)) return;
        const auto result = core.visitLocalFile(file.path, {file.file, file.placementVersion},
            [&](const LocalDirectoryFile &capture) {
                if (capture.pending || capture.archive.empty() || capture.recording.empty()) return;
                auto [track, metadata] = LocalCatalogue::projectLocalFile(capture, path);
                if (!track.scanError.isEmpty()) return;
                const auto *binding = file.memberships.size() == 1 ? &file.memberships.front() : nullptr;
                setIdentity(track, capture.recording, binding);
                QStringList genres = GenreTags::fromMetadata(metadata);
                for (auto &genre : genres) genre = GenreTags::folded(genre);
                QStringList media;
                for (auto it = metadata.tags.cbegin(); it != metadata.tags.cend(); ++it)
                    if (it.key().compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) media.append(it.value());
                files.insert(path, {std::move(track), std::move(genres), std::move(media)});
            });
        if (!result) failure = result.error();
    }, {});
    if (!fresh) return std::unexpected(fresh.error());
    if (failure) return std::unexpected(*failure);

    const auto bridged = core.visitBridgedLocalFiles([&](std::string_view file, std::string_view locator,
        std::string_view recording, const Value &columns) {
        const auto url = QUrl::fromEncoded(QByteArrayView(locator.data(), locator.size()).toByteArray(), QUrl::StrictMode);
        if (!url.isLocalFile() || !url.host().isEmpty()) return;
        const auto path = url.toLocalFile();
        if (files.contains(path) || !LibraryScanner::isSupportedAudioFile(path) || !bridgeRowForPath(columns, path)) return;
        const auto native = QFile::encodeName(path).toStdString();
        if (!inLibraryRoots(native, roots)) return;
        auto track = bridgeTrack(columns, path, file);
        setIdentity(track, recording, nullptr);
        if (const auto canonical = core.canonical(AliasRelation::SameAs, recording))
            track.localCatalogue->canonicalRecording = display(canonical->canonical);
        MetadataBlob::FullMetadata metadata;
        metadata.tags.insert(QStringLiteral("GENRE"), stringList(member(columns, "genre_tags")));
        auto genres = GenreTags::fromMetadata(metadata);
        for (auto &genre : genres) genre = GenreTags::folded(genre);
        files.insert(path, {std::move(track), std::move(genres), stringList(member(columns, "media_tags"))});
    });
    if (!bridged) return std::unexpected(bridged.error());

    for (auto &file : files) {
        applySelectedRating(core, file);
    }
    return files;
} catch (const AsyncStoreRejection &failure) {
    return std::unexpected(rejectionError(failure));
}

CoreResult<std::optional<File>> readFile(const CoreStore &core, const Database &config, const QString &path)
try {
    if (!path.startsWith(u'/') || path.contains(u'\0') || QDir::cleanPath(path) != path
        || !LibraryScanner::isSupportedAudioFile(path)) {
        return std::optional<File>{};
    }
    const auto native = QFile::encodeName(path).toStdString();
    if (LocalCatalogue::representablePath(native) != path) {
        return std::optional<File>{};
    }
    const auto roots = LocalCatalogue::configuredLocalRoots(config, {});
    if (!inLibraryRoots(native, roots)) {
        return std::optional<File>{};
    }

    std::optional<File> result;
    const auto lookup = core.visitLocalCatalogueFile(native, roots,
        [&](const LocalDirectoryFile &capture, const std::vector<LocalCatalogueFile::Membership> &memberships) {
            if (capture.pending || capture.archive.empty() || capture.recording.empty()) return;
            auto [track, metadata] = LocalCatalogue::projectLocalFile(capture, path);
            if (!track.scanError.isEmpty()) return;
            const auto *binding = memberships.size() == 1 ? &memberships.front() : nullptr;
            setIdentity(track, capture.recording, binding);
            QStringList genres = GenreTags::fromMetadata(metadata);
            for (auto &genre : genres) genre = GenreTags::folded(genre);
            QStringList media;
            for (auto it = metadata.tags.cbegin(); it != metadata.tags.cend(); ++it)
                if (it.key().compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) media.append(it.value());
            result = File{std::move(track), std::move(genres), std::move(media)};
        });
    if (!lookup) return std::unexpected(lookup.error());

    if (!result && *lookup == LocalCatalogueFileLookup::NotManaged) {
        const auto bridged = core.visitBridgedLocalFileByPath(native,
            [&](std::string_view file, std::string_view recording, const Value &columns) {
                if (result || !bridgeRowForPath(columns, path)) return;
                auto track = bridgeTrack(columns, path, file);
                setIdentity(track, recording, nullptr);
                if (const auto canonical = core.canonical(AliasRelation::SameAs, recording))
                    track.localCatalogue->canonicalRecording = display(canonical->canonical);
                MetadataBlob::FullMetadata metadata;
                metadata.tags.insert(QStringLiteral("GENRE"), stringList(member(columns, "genre_tags")));
                auto genres = GenreTags::fromMetadata(metadata);
                for (auto &genre : genres) genre = GenreTags::folded(genre);
                result = File{std::move(track), std::move(genres), stringList(member(columns, "media_tags"))};
            });
        if (!bridged) return std::unexpected(bridged.error());
    }

    if (result) {
        applySelectedRating(core, *result);
    }
    return result;
} catch (const AsyncStoreRejection &failure) {
    return std::unexpected(rejectionError(failure));
}

std::unique_ptr<FeatureStore> analysis(const FeatureStore &store, const Files &files)
{
    QList<FeatureStore::SelectedFile> selected;
    selected.reserve(files.size());
    for (const auto &file : files) {
        const auto &track = file.track;
        const auto &identity = track.localFile;
        if (identity && identity->placementVersion > 0)
            selected.push_back({track.path, identity->observed});
    }
    return store.forSelectedFiles(selected);
}

CoreResult<std::string> observedRecording(const CoreStore &core, const Track &track,
    const std::optional<std::vector<std::string>> &roots)
{
    const auto &path = track.path;
    if (!path.startsWith(u'/') || path.contains(u'\0') || QDir::cleanPath(path) != path
        || !LibraryScanner::isSupportedAudioFile(path))
        return std::string{};
    const auto native = QFile::encodeName(path).toStdString();
    if (LocalCatalogue::representablePath(native) != path || !inLibraryRoots(native, roots)) return std::string{};

    auto recording = core.currentObservedRecordingForPath(native);
    if (!recording || !recording->empty()) return recording;

    const auto tryFile = [&](std::string_view file) -> CoreResult<void> {
        if (prefix(file) != "file") return {};
        return core.visitBridgedLocalFile(file, native, [&](std::string_view subject, const Value &columns) {
            if (bridgeRowForPath(columns, path)) *recording = subject;
        });
    };
    if (track.localFile) {
        const auto fallback = tryFile(track.localFile->id.toStdString());
        if (!fallback) return std::unexpected(fallback.error());
        if (!recording->empty()) return recording;
    }
    if (!track.queueOccurrenceBody.isEmpty()) {
        const auto &bytes = track.queueOccurrenceBody;
        const auto occurrence = decodeRecord(ByteView{
            reinterpret_cast<const std::uint8_t *>(bytes.constData()), static_cast<std::size_t>(bytes.size())});
        const auto fallback = tryFile(textMember(occurrence, "bound_to"));
        if (!fallback) return std::unexpected(fallback.error());
    }
    return recording;
}

CoreResult<bool> readFlag(const CoreStore &core, const CoreInstallation &installation,
    std::string_view subject, RadioAnnotation key)
{
    auto annotation = AnnotationKey{installation.listener, std::string(subject), std::string(radioAnnotationKind(key))};
    const auto exact = [&](const std::string &listener) -> CoreResult<std::optional<bool>> {
        annotation.listener = listener;
        const auto heads = core.annotationHeads(annotation);
        if (!heads) return std::unexpected(heads.error());
        if (heads->ids.empty()) return std::optional<bool>{};
        for (const auto &id : heads->ids) {
            const auto held = core.find(id);
            if (!held) return std::unexpected(held.error());
            if (!*held) continue;
            const auto body = decodeRecord((*held)->body);
            const auto *value = get<bool>(member(body, "value"));
            if (textMember(body, "state") == "set" && value && *value) return std::optional<bool>{true};
        }
        return std::optional<bool>{false};
    };
    const auto own = exact(installation.listener);
    if (!own) return std::unexpected(own.error());
    if (*own) return **own;
    const auto listeners = core.canonical(AliasRelation::SameListener, installation.listener);
    if (!listeners) return std::unexpected(listeners.error());
    for (const auto &listener : listeners->members) {
        if (listener == installation.listener) continue;
        const auto inherited = exact(listener);
        if (!inherited) return std::unexpected(inherited.error());
        if (inherited->value_or(false)) return true;
    }
    return false;
}

bool flag(const CoreStore &core, const CoreInstallation &installation, std::string_view subject, RadioAnnotation key)
{
    return readFlag(core, installation, subject, key).value_or(false);
}

bool flag(const CoreStore &core, const Track &track, RadioAnnotation key)
{
    if (!track.localFile || !track.localCatalogue) return false;
    const auto installation = core.installation();
    if (!installation) return false;
    const auto &subject = key == RadioAnnotation::ContentPin ? track.localFile->id : track.localCatalogue->observedRecording;
    return flag(core, *installation, subject.toStdString(), key);
}

RadioCandidateRow candidateRow(const File &file)
{
    const auto &track = file.track;
    const auto date = track.originalDate.isEmpty() ? track.date : track.originalDate;
    return {track.path, track.artistName, track.title, track.albumArtistName, track.albumTitle,
        track.musicBrainz.recordingId, track.musicBrainz.releaseGroupId, file.foldedGenres,
        date.size() >= 4 ? QStringView(date).left(4).toInt() : 0,
        track.effectiveRating0To100, track.hasUserRating};
}

}
