#include "reco/SelectedRadioLibrary.h"

#include "core/GenreTags.h"
#include "db/AsyncStoreWorker.h"
#include "musicdata/ReaderRules.h"
#include "native/Utf8.h"
#include "projections/CatalogueCompiler.h"
#include "projections/CatalogueSnapshot.h"
#include "runtime/LocalCatalogue.h"
#include "scanner/LibraryScanner.h"
#include "search/SearchSource.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace SelectedRadioLibrary {
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace muzaiten::projections;

namespace {

std::string display(std::string_view value)
{
    return std::string(value);
}

bool isCleanAbsolutePath(std::string_view path)
{
    if (path.empty() || path.front() != '/') {
        return false;
    }
    if (path.size() == 1) {
        return true;
    }
    if (path.back() == '/') {
        return false;
    }
    std::size_t i = 1;
    while (i < path.size()) {
        std::size_t next = path.find('/', i);
        if (next == std::string_view::npos) next = path.size();
        const std::string_view part = path.substr(i, next - i);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        i = next + 1;
    }
    return true;
}

int hexValue(char ch) noexcept
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

std::optional<std::string> parseLocalFileUrl(std::string_view locator)
{
    // Strict RFC 8089 file URI with empty host: "file:///..." or "file:/...".
    if (locator.size() < 6) {
        return std::nullopt;
    }
    auto lowerAscii = [](char c) -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    };
    if (lowerAscii(locator[0]) != 'f' || lowerAscii(locator[1]) != 'i'
        || lowerAscii(locator[2]) != 'l' || lowerAscii(locator[3]) != 'e'
        || locator[4] != ':') {
        return std::nullopt;
    }
    std::string_view rest = locator.substr(5);
    if (rest.starts_with("//")) {
        rest.remove_prefix(2);
        // Empty authority requires the path to start immediately with '/'.
        if (rest.empty() || rest.front() != '/') {
            return std::nullopt;
        }
    } else if (!rest.starts_with("/")) {
        return std::nullopt;
    }

    std::string decoded;
    decoded.reserve(rest.size());
    for (std::size_t i = 0; i < rest.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(rest[i]);
        if (c < 0x20 || c == 0x7F || c == '?' || c == '#') {
            return std::nullopt;
        }
        if (c == '%') {
            if (i + 2 >= rest.size()) {
                return std::nullopt;
            }
            const int hi = hexValue(rest[i + 1]);
            const int lo = hexValue(rest[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            decoded.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            decoded.push_back(static_cast<char>(c));
        }
    }
    return decoded;
}

std::vector<std::string> splitUnitSeparated(std::string_view raw)
{
    std::vector<std::string> out;
    if (raw.empty()) return out;
    std::size_t pos = 0;
    while (pos <= raw.size()) {
        const std::size_t next = raw.find('\x1F', pos);
        const std::size_t end = next == std::string_view::npos ? raw.size() : next;
        if (end > pos) {
            out.emplace_back(raw.data() + pos, end - pos);
        }
        if (next == std::string_view::npos) break;
        pos = next + 1;
    }
    return out;
}

template<class T = int>
T integer(const Value &body, std::string_view key, T missing = 0)
{
    if (const auto *value = get<std::uint64_t>(member(body, key)))
        return std::in_range<T>(*value) ? static_cast<T>(*value) : missing;
    return missing;
}

Track bridgeTrack(const Value &columns, const std::string &path, std::string_view file)
{
    const auto text = [&](std::string_view key) { return display(textMember(columns, key)); };
    const std::filesystem::path fsPath(path);
    Track track;
    track.path = path;
    track.filename = fsPath.filename().string();
    track.parentDir = fsPath.parent_path().string();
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
    track.durationMs = integer<std::int64_t>(columns, "duration_ms");
    track.fileSize = integer<std::int64_t>(columns, "file_size");
    track.fileMtime = integer<std::int64_t>(columns, "file_mtime");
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
        identity.release = *binding->source.release;
        identity.slot = binding->source.target;
        identity.albumKey = identity.release;
    } else {
        identity.albumKey = track.localFile->id;
    }
    if (binding) {
        for (const auto &link : binding->source.links) identity.sourceLinks.push_back(link);
        for (const auto &link : binding->source.playsRecording) identity.playLinks.push_back(link);
    }
    track.localCatalogue = std::move(identity);
}

std::vector<std::string> stringList(const Value *value)
{
    std::vector<std::string> result;
    for (const auto &item : items(value)) result.emplace_back(asText(item));
    return result;
}

bool bridgeRowForPath(const Value &columns, const std::string &path)
{
    return path == textMember(columns, "path") && textMember(columns, "scan_error").empty()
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

std::set<std::string, std::less<>> expandFlagsWithAliases(
    const std::set<std::string, std::less<>> &raw,
    const std::map<std::string, std::string, std::less<>> *aliases)
{
    std::set<std::string, std::less<>> expanded = raw;
    if (aliases && !aliases->empty()) {
        for (const std::string &subject : raw) {
            if (const auto it = aliases->find(subject); it != aliases->end()) {
                expanded.insert(it->second);
            }
        }
    }
    return expanded;
}

void applyBulkRatingAndFlags(File &file,
                             const std::map<std::string, ActiveRating, std::less<>> &ratings,
                             const CoreStore::ActiveRadioFlags &flags,
                             const std::map<std::string, std::string, std::less<>> *aliases,
                             const std::set<std::string, std::less<>> &expandedNeverRadio,
                             const std::set<std::string, std::less<>> &expandedNoLearn)
{
    const auto &identity = *file.track.localCatalogue;
    const auto applyFor = [&](const std::string &rec) {
        if (rec.empty()) return;
        const auto it = ratings.find(rec);
        if (it == ratings.end() || it->second.state == PersonalState::Unobserved) return;
        file.track.hasUserRating = it->second.state == PersonalState::Set
            || it->second.state == PersonalState::Cleared;
        file.track.effectiveRating0To100 = it->second.score
            ? static_cast<int>(*it->second.score) : Rating::unset;
    };
    applyFor(identity.recording);
    if (!file.track.hasUserRating && identity.observedRecording != identity.recording) {
        applyFor(identity.observedRecording);
    }
    if (!file.track.hasUserRating) {
        file.track.effectiveRating0To100 = file.track.rating0To100;
    }
    const std::string &obsRec = identity.observedRecording;
    const std::string &rec = identity.recording;
    const std::string &canon = identity.canonicalRecording;
    const auto hasCanonicalFlag = [&](const std::set<std::string, std::less<>> &expanded) {
        if (expanded.empty()) return false;
        for (const std::string *id : {&obsRec, &rec, &canon}) {
            if (id->empty()) continue;
            if (expanded.contains(*id)) return true;
            if (aliases && !aliases->empty()) {
                if (const auto it = aliases->find(*id); it != aliases->end() && expanded.contains(it->second)) {
                    return true;
                }
            }
        }
        return false;
    };
    file.neverRadio = !obsRec.empty() && flags.neverRadio.contains(obsRec);
    file.noLearn = !obsRec.empty() && flags.noLearn.contains(obsRec);
    file.canonicalNeverRadio = hasCanonicalFlag(expandedNeverRadio);
    file.canonicalNoLearn = hasCanonicalFlag(expandedNoLearn);
    file.contentPin = file.track.localFile && !file.track.localFile->id.empty()
        && flags.contentPin.contains(file.track.localFile->id);
}

bool isEligibleRadioTrack(const PackedTrack &tr) noexcept
{
    return !(tr.flags & TrackFlagMpd)
        && (tr.flags & TrackFlagSupportedAudio)
        && !(tr.flags & TrackFlagHasScanError)
        && (tr.flags & TrackFlagHasLocalFile)
        && (tr.flags & TrackFlagHasLocalCatalogue);
}

CoreResult<void> appendBridgedFiles(const CoreStore &core,
                                    const std::optional<std::vector<std::string>> &roots,
                                    Files &files,
                                    const std::map<std::string, ActiveRating, std::less<>> *preloadedRatings,
                                    const CoreStore::ActiveRadioFlags *preloadedFlags,
                                    const std::map<std::string, std::string, std::less<>> *preloadedAliases = nullptr,
                                    const std::set<std::string, std::less<>> *preloadedExpandedNever = nullptr,
                                    const std::set<std::string, std::less<>> *preloadedExpandedNoLearn = nullptr)
{
    std::optional<std::map<std::string, std::string, std::less<>>> lazyAliases;
    std::optional<std::map<std::string, ActiveRating, std::less<>>> lazyRatings;
    std::optional<CoreStore::ActiveRadioFlags> lazyFlags;
    std::optional<std::set<std::string, std::less<>>> lazyExpandedNever;
    std::optional<std::set<std::string, std::less<>>> lazyExpandedNoLearn;
    std::optional<CoreError> failure;

    const auto bridged = core.visitBridgedLocalFiles([&](std::string_view file, std::string_view locator,
        std::string_view recording, const Value &columns) {
        if (failure) return;
        const auto parsedPath = parseLocalFileUrl(locator);
        if (!parsedPath) return;
        const std::string &path = *parsedPath;
        if (files.contains(path) || !LibraryScanner::isSupportedAudioFile(path) || !bridgeRowForPath(columns, path)) return;
        if (!inLibraryRoots(path, roots)) return;
        if (!preloadedAliases && !lazyAliases) {
            auto loaded = core.allRecordingAliases();
            if (!loaded) { failure = loaded.error(); return; }
            lazyAliases = std::move(*loaded);
        }
        const auto *aliasMap = preloadedAliases ? preloadedAliases : &*lazyAliases;
        if (!preloadedRatings && !lazyRatings) {
            const auto install = core.installation();
            if (!install) { failure = install.error(); return; }
            auto r = core.allActiveRatings(install->listener);
            if (!r) { failure = r.error(); return; }
            auto f = core.allActiveRadioFlags(install->listener);
            if (!f) { failure = f.error(); return; }
            lazyRatings = std::move(*r);
            lazyFlags = std::move(*f);
        }
        const auto &flagRef = preloadedFlags ? *preloadedFlags : *lazyFlags;
        if (!preloadedExpandedNever && !lazyExpandedNever) {
            lazyExpandedNever = expandFlagsWithAliases(flagRef.neverRadio, aliasMap);
            lazyExpandedNoLearn = expandFlagsWithAliases(flagRef.noLearn, aliasMap);
        }
        auto track = bridgeTrack(columns, path, file);
        setIdentity(track, recording, nullptr);
        if (const auto it = aliasMap->find(recording); it != aliasMap->end()) {
            track.localCatalogue->canonicalRecording = it->second;
        }
        MetadataBlob::FullMetadata metadata;
        metadata.tags["GENRE"] = stringList(member(columns, "genre_tags"));
        std::vector<std::string> genres;
        for (const auto &genre : GenreTags::fromMetadata(metadata)) {
            genres.push_back(GenreTags::folded(genre));
        }
        File entry{std::move(track), std::move(genres), stringList(member(columns, "media_tags"))};
        applyBulkRatingAndFlags(entry,
            preloadedRatings ? *preloadedRatings : *lazyRatings,
            flagRef,
            aliasMap,
            preloadedExpandedNever ? *preloadedExpandedNever : *lazyExpandedNever,
            preloadedExpandedNoLearn ? *preloadedExpandedNoLearn : *lazyExpandedNoLearn);
        files.insert_or_assign(path, std::move(entry));
    });
    if (!bridged) return std::unexpected(bridged.error());
    if (failure) return std::unexpected(*failure);
    return {};
}

} // namespace

CoreResult<SnapshotHandle> openSnapshot(CoreStore &core, const Database &config,
                                        const CorePath &corePath, bool allowCompile,
                                        std::optional<std::uint64_t> ratingsReadAt,
                                        const std::function<bool()> &cancelled)
try {
    SnapshotHandle handle;
    const std::string cachePath = catalogueProjectionPath(corePath);
    handle.snapshot = currentCatalogue(config, corePath, core);
    std::unique_ptr<CatalogueBuildTurn> turn;
    if (!handle.snapshot && allowCompile && cancelled) {
        turn = CatalogueBuildTurn::wait(cachePath, cancelled);
        if (!turn) return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Reading the library was cancelled"});
        handle.snapshot = currentCatalogue(config, corePath, core);
    }
    const bool opened = handle.snapshot != nullptr;
    if (!handle.snapshot && allowCompile) {
        auto compiled = compileCatalogueProjection(config, corePath, core, {}, cancelled, /*writeProjectionFile=*/true,
            nullptr, std::nullopt, ratingsReadAt.value_or(0));
        if (compiled.ok && compiled.snapshot) {
            handle.snapshot = std::move(compiled.snapshot);
        }
        if (!handle.snapshot && cancelled && cancelled())
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Reading the library was cancelled"});
    }
    turn.reset();
    if (handle.snapshot) {
        handle.delta = CatalogueRegistry::deltaFor(cachePath);
        if (allowCompile) {
            // The stamp does not follow ratings, so a saved index can miss the
            // ones made since it was written. A compiled one has read them.
            if (opened) {
                if (!ratingsReadAt || handle.delta->version() != *ratingsReadAt)
                    handle.delta = std::make_shared<CatalogueDelta>(*handle.delta);
                handle.delta->applyStoredRatings(*handle.snapshot, Search::readStoredRatings(core),
                    ratingsReadAt.value_or(std::numeric_limits<std::uint64_t>::max()));
            }
            bool foundBridged = false;
            const auto check = core.visitBridgedLocalFiles([&](std::string_view, std::string_view,
                std::string_view, const Value &) {
                foundBridged = true;
            });
            if (!check) return std::unexpected(check.error());
            handle.hasBridged = foundBridged;
        }
    }
    return handle;
} catch (const AsyncStoreRejection &failure) {
    return std::unexpected(rejectionError(failure));
}

CoreResult<Files> read(const CoreStore &core, const Database &config, const CorePath *corePath,
                       const std::function<bool()> &cancelled)
try {
    Files files;
    const auto roots = LocalCatalogue::configuredLocalRoots(config, {});

    // Fast path 1: hydrate directly from shared mmap CatalogueSnapshot when CorePath is supplied.
    if (corePath != nullptr) {
        auto handle = openSnapshot(const_cast<CoreStore &>(core), config, *corePath, /*allowCompile=*/true,
            std::nullopt, cancelled);
        if (!handle) return std::unexpected(handle.error());
        if (handle->snapshot) {
            const auto &snap = *handle->snapshot;
            const CatalogueDelta *delta = handle->delta.get();
            const auto tracks = snap.tracks();
            for (std::size_t i = 0; i < tracks.size(); ++i) {
                const PackedTrack &tr = tracks[i];
                if (!isEligibleRadioTrack(tr)) continue;
                if (i > 0 && tr.path == tracks[i - 1].path) continue;
                const auto idx = static_cast<std::uint32_t>(i);
                File entry;
                entry.track = snap.materializeRadioTrack(idx, delta);
                entry.foldedGenres = snap.trackFoldedGenres(idx);
                entry.media = snap.trackMediaTags(idx);
                snap.resolveRadioFlags(idx, delta, entry.neverRadio, entry.noLearn, entry.contentPin);
                bool unusedPin = false;
                snap.resolveCanonicalRadioFlags(idx, delta, entry.canonicalNeverRadio, entry.canonicalNoLearn, unusedPin);
                const std::string path = entry.track.path;
                files.insert_or_assign(path, std::move(entry));
            }
            if (handle->hasBridged) {
                const auto bridged = appendBridgedFiles(core, roots, files, nullptr, nullptr);
                if (!bridged) return std::unexpected(bridged.error());
            }
            return files;
        }
    }

    // Fast path 2 (bulk SQL fallback: zero N+1 per-file queries or rating/flag lookups):
    const auto install = core.installation();
    if (!install) return std::unexpected(install.error());
    const auto activeRatings = core.allActiveRatings(install->listener);
    if (!activeRatings) return std::unexpected(activeRatings.error());
    const auto activeFlags = core.allActiveRadioFlags(install->listener);
    if (!activeFlags) return std::unexpected(activeFlags.error());
    const auto recordingAliases = core.allRecordingAliases();
    if (!recordingAliases) return std::unexpected(recordingAliases.error());
    const auto expandedNeverRadio = expandFlagsWithAliases(activeFlags->neverRadio, &*recordingAliases);
    const auto expandedNoLearn = expandFlagsWithAliases(activeFlags->noLearn, &*recordingAliases);

    // Collect single-membership bindings from local catalogue once.
    std::map<std::string, LocalCatalogueFile::Membership, std::less<>> singleBindingByFile;
    std::map<std::string, std::string, std::less<>> observedByFile;
    const auto cat = core.visitLocalCatalogue(roots, [&](LocalCatalogueFile file) {
        if (file.observedRecording.empty()) return;
        observedByFile.emplace(file.file, file.observedRecording);
        if (file.memberships.size() == 1) {
            singleBindingByFile.emplace(std::move(file.file), std::move(file.memberships.front()));
        }
    }, {});
    if (!cat) return std::unexpected(cat.error());

    // Stream v29 ops_file_summary rows once (zero per-file visitLocalFile queries,
    // zero MetadataBlob::decodeChecked when radio summary columns are present).
    const auto summaries = core.visitLocalFileSummaries(roots, [&](const CoreStore::LocalFileSummaryRow &row) {
        if (row.recording.empty()) return;
        if (!row.hasSummary && row.archive.empty()) return;
        const auto path = LocalCatalogue::representablePath(row.path);
        if (path.empty() || !LibraryScanner::isSupportedAudioFile(path)) return;

        Track track;
        std::vector<std::string> genres;
        std::vector<std::string> media;
        if (row.hasSummary && row.hasRadioSummary) {
            track = LocalCatalogue::projectLocalSummary(row, path);
            genres = splitUnitSeparated(row.genres);
            media = splitUnitSeparated(row.mediaTags);
        } else {
            LocalDirectoryFile capture{row.path, row.fileId, row.placementVersion, row.signature, false,
                row.observed, row.archive, row.archiveSize, row.durationMs, row.recording, false};
            auto [projected, metadata] = LocalCatalogue::projectLocalFile(capture, path);
            if (!projected.scanError.empty()) return;
            track = std::move(projected);
            genres.clear();
            for (const auto &genre : GenreTags::fromMetadata(metadata)) {
                genres.push_back(GenreTags::folded(genre));
            }
            for (const auto &[key, vals] : metadata.tags) {
                if (muzaiten::native::equalsIgnoreCaseAscii(key, "MEDIA")) {
                    for (const auto &v : vals) media.push_back(v);
                }
            }
        }
        if (!track.scanError.empty()) return;
        const auto bindIt = singleBindingByFile.find(row.fileId);
        const auto *binding = bindIt == singleBindingByFile.end() ? nullptr : &bindIt->second;
        const auto observedIt = observedByFile.find(row.fileId);
        const auto observed = observedIt == observedByFile.end() ? std::string_view(row.recording) : observedIt->second;
        setIdentity(track, observed, binding);
        if (binding == nullptr) {
            if (const auto aliasIt = recordingAliases->find(observed); aliasIt != recordingAliases->end()) {
                track.localCatalogue->canonicalRecording = aliasIt->second;
            }
        }
        File entry{std::move(track), std::move(genres), std::move(media)};
        applyBulkRatingAndFlags(entry, *activeRatings, *activeFlags, &*recordingAliases,
                                expandedNeverRadio, expandedNoLearn);
        files.insert_or_assign(path, std::move(entry));
    }, {});
    if (!summaries) return std::unexpected(summaries.error());

    const auto bridged = appendBridgedFiles(core, roots, files, &*activeRatings, &*activeFlags,
                                            &*recordingAliases, &expandedNeverRadio, &expandedNoLearn);
    if (!bridged) return std::unexpected(bridged.error());
    return files;
} catch (const AsyncStoreRejection &failure) {
    return std::unexpected(rejectionError(failure));
}

CoreResult<std::optional<File>> readFile(const CoreStore &core, const Database &config, const std::string &path)
try {
    if (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos
        || !isCleanAbsolutePath(path) || !LibraryScanner::isSupportedAudioFile(path)) {
        return std::optional<File>{};
    }
    if (LocalCatalogue::representablePath(path) != path) {
        return std::optional<File>{};
    }
    const auto roots = LocalCatalogue::configuredLocalRoots(config, {});
    if (!inLibraryRoots(path, roots)) {
        return std::optional<File>{};
    }

    std::optional<File> result;
    const auto lookup = core.visitLocalCatalogueFile(path, roots,
        [&](const LocalDirectoryFile &capture, const std::vector<LocalCatalogueFile::Membership> &memberships) {
            if (capture.pending || capture.archive.empty() || capture.recording.empty()) return;
            auto [track, metadata] = LocalCatalogue::projectLocalFile(capture, path);
            if (!track.scanError.empty()) return;
            const auto *binding = memberships.size() == 1 ? &memberships.front() : nullptr;
            const auto observed = core.standingRecording(capture.id, capture.recording)
                .value_or(std::string(capture.recording));
            setIdentity(track, observed, binding);
            if (binding == nullptr) {
                if (const auto canonical = core.canonical(AliasRelation::SameAs, observed)) {
                    track.localCatalogue->canonicalRecording = canonical->canonical;
                }
            }
            std::vector<std::string> genres;
            for (const auto &genre : GenreTags::fromMetadata(metadata)) {
                genres.push_back(GenreTags::folded(genre));
            }
            std::vector<std::string> media;
            for (const auto &[key, vals] : metadata.tags) {
                if (muzaiten::native::equalsIgnoreCaseAscii(key, "MEDIA")) {
                    for (const auto &v : vals) media.push_back(v);
                }
            }
            result = File{std::move(track), std::move(genres), std::move(media)};
        });
    if (!lookup) return std::unexpected(lookup.error());

    if (!result && *lookup == LocalCatalogueFileLookup::NotManaged) {
        const auto bridged = core.visitBridgedLocalFileByPath(path,
            [&](std::string_view file, std::string_view recording, const Value &columns) {
                if (result || !bridgeRowForPath(columns, path)) return;
                auto track = bridgeTrack(columns, path, file);
                setIdentity(track, recording, nullptr);
                if (const auto canonical = core.canonical(AliasRelation::SameAs, recording))
                    track.localCatalogue->canonicalRecording = canonical->canonical;
                MetadataBlob::FullMetadata metadata;
                metadata.tags["GENRE"] = stringList(member(columns, "genre_tags"));
                std::vector<std::string> genres;
                for (const auto &genre : GenreTags::fromMetadata(metadata)) {
                    genres.push_back(GenreTags::folded(genre));
                }
                result = File{std::move(track), std::move(genres), stringList(member(columns, "media_tags"))};
            });
        if (!bridged) return std::unexpected(bridged.error());
    }

    if (result) {
        applySelectedRating(core, *result);
        if (const auto install = core.installation()) {
            const auto &identity = *result->track.localCatalogue;
            const std::string &obsRec = identity.observedRecording;
            const std::string &rec = identity.recording;
            const std::string &canon = identity.canonicalRecording;
            if (!obsRec.empty()) {
                result->neverRadio = flag(core, *install, obsRec, RadioAnnotation::NeverRadio);
                result->noLearn = flag(core, *install, obsRec, RadioAnnotation::NoLearn);
            }
            result->canonicalNeverRadio = result->neverRadio;
            result->canonicalNoLearn = result->noLearn;
            if (!result->canonicalNeverRadio || !result->canonicalNoLearn) {
                std::set<std::string, std::less<>> subjects;
                for (const std::string *seed : {&obsRec, &rec, &canon}) {
                    if (seed->empty()) continue;
                    subjects.insert(*seed);
                    if (const auto group = core.canonical(AliasRelation::SameAs, *seed)) {
                        for (const std::string &member : group->members) {
                            if (!member.empty()) subjects.insert(member);
                        }
                    }
                }
                for (const std::string &subj : subjects) {
                    if (subj == obsRec) continue;
                    if (!result->canonicalNeverRadio && flag(core, *install, subj, RadioAnnotation::NeverRadio)) {
                        result->canonicalNeverRadio = true;
                    }
                    if (!result->canonicalNoLearn && flag(core, *install, subj, RadioAnnotation::NoLearn)) {
                        result->canonicalNoLearn = true;
                    }
                    if (result->canonicalNeverRadio && result->canonicalNoLearn) break;
                }
            }
            if (result->track.localFile && !result->track.localFile->id.empty()) {
                result->contentPin = flag(core, *install, result->track.localFile->id,
                                          RadioAnnotation::ContentPin);
            }
        }
    }
    return result;
} catch (const AsyncStoreRejection &failure) {
    return std::unexpected(rejectionError(failure));
}

std::unique_ptr<FeatureStore> analysis(const FeatureStore &store, const Files &files)
{
    std::vector<FeatureStore::SelectedFile> selected;
    selected.reserve(files.size());
    for (const auto &[path, file] : files) {
        const auto &track = file.track;
        const auto &identity = track.localFile;
        if (identity && identity->placementVersion > 0)
            selected.push_back({track.path, identity->observed});
    }
    return store.forSelectedFiles(selected);
}

std::unique_ptr<FeatureStore> analysis(const FeatureStore &store, const CatalogueSnapshot &snapshot)
{
    const auto tracks = snapshot.tracks();
    std::vector<FeatureStore::SelectedFile> selected;
    selected.reserve(tracks.size());
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const PackedTrack &tr = tracks[i];
        if (!isEligibleRadioTrack(tr) || tr.placementVersion <= 0) continue;
        if (i > 0 && tr.path == tracks[i - 1].path) continue;
        ScanReadWitness witness;
        witness.signature.size = tr.obsSize;
        witness.signature.mtimeSeconds = tr.obsMtime;
        if (tr.flags & TrackFlagHasMtimeNsec) {
            witness.signature.mtimeNanoseconds = static_cast<int>(tr.mtimeNsec);
        }
        witness.device = tr.device;
        witness.inode = tr.inode;
        witness.ctimeSeconds = tr.ctimeSec;
        witness.ctimeNanoseconds = static_cast<int>(tr.ctimeNsec);
        selected.push_back({snapshot.str(tr.path), witness});
    }
    return store.forSelectedFiles(selected);
}

CoreResult<std::string> observedRecording(const CoreStore &core, const Track &track,
    const std::optional<std::vector<std::string>> &roots)
{
    const auto &path = track.path;
    if (path.empty() || path.front() != '/' || path.find('\0') != std::string::npos
        || !isCleanAbsolutePath(path) || !LibraryScanner::isSupportedAudioFile(path))
        return std::string{};
    if (LocalCatalogue::representablePath(path) != path || !inLibraryRoots(path, roots)) return std::string{};

    auto recording = core.currentObservedRecordingForPath(path);
    if (!recording || !recording->empty()) return recording;

    const auto tryFile = [&](std::string_view file) -> CoreResult<void> {
        if (prefix(file) != "file") return {};
        return core.visitBridgedLocalFile(file, path, [&](std::string_view subject, const Value &columns) {
            if (bridgeRowForPath(columns, path)) *recording = subject;
        });
    };
    if (track.localFile) {
        const auto fallback = tryFile(track.localFile->id);
        if (!fallback) return std::unexpected(fallback.error());
        if (!recording->empty()) return recording;
    }
    if (!track.queueOccurrenceBody.empty()) {
        const auto &bytes = track.queueOccurrenceBody;
        const auto occurrence = decodeRecord(ByteView{bytes.data(), bytes.size()});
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
    return flag(core, *installation, subject, key);
}

RadioCandidateRow candidateRow(const File &file)
{
    const auto &track = file.track;
    const auto &date = track.originalDate.empty() ? track.date : track.originalDate;
    int year = 0;
    if (date.size() >= 4) {
        // A date such as 12/05/1999 starts with a shorter number, which is no year.
        const auto [end, ec] = std::from_chars(date.data(), date.data() + 4, year);
        if (ec != std::errc{} || end != date.data() + 4 || year < 0) year = 0;
    }
    return {track.path, track.artistName, track.title, track.albumArtistName, track.albumTitle,
        track.musicBrainz.recordingId, track.musicBrainz.releaseGroupId, file.foldedGenres,
        year, track.effectiveRating0To100, track.hasUserRating};
}

RadioCandidateRow candidateRow(const CatalogueSnapshot &snapshot, std::uint32_t index, const CatalogueDelta *delta)
{
    const auto tracks = snapshot.tracks();
    if (index >= tracks.size()) return {};
    const PackedTrack &tr = tracks[index];
    int effectiveRating = tr.effectiveRating;
    bool hasUserRating = (tr.flags & TrackFlagHasUserRating) != 0;
    if (delta && !delta->isEmpty()) {
        if (const auto edit = delta->ratingFor(snapshot.string(tr.path), snapshot.string(tr.recording),
                                               snapshot.string(tr.canonicalRecording), snapshot.string(tr.observedRecording))) {
            effectiveRating = edit->effectiveRating;
            hasUserRating = edit->hasUserRating;
        }
    }
    const bool useFileFields = (tr.flags & TrackFlagHasRadioSummary) != 0;
    return {
        snapshot.str(tr.path),
        snapshot.str(tr.artistName),
        snapshot.str(useFileFields ? tr.fileTitle : tr.title),
        snapshot.str(useFileFields ? tr.fileAlbumArtist : tr.albumArtistName),
        snapshot.str(useFileFields ? tr.fileAlbumTitle : tr.albumTitle),
        snapshot.str(tr.mbRecordingId),
        snapshot.str(tr.mbReleaseGroupId),
        snapshot.trackFoldedGenres(index),
        tr.radioYear,
        effectiveRating,
        hasUserRating,
    };
}

} // namespace SelectedRadioLibrary
