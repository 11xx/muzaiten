#pragma once

#include "core/Album.h"
#include "core/Artist.h"
#include "core/Rating.h"
#include "core/Track.h"
#include "projections/MappedProjection.h"
#include "search/SearchMatcher.h"
#include "search/SearchRecord.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace muzaiten::projections {

inline constexpr std::array<char, 8> kCatalogueMagic = {'M', 'Z', 'T', 'C', 'A', 'T', '\0', '\0'};
inline constexpr std::uint32_t kCatalogueFormatVersion = 3;

enum CatalogueSectionId : std::uint32_t {
    CatSecMeta = 1,
    CatSecStrings = 2,
    CatSecStringRefs = 3,
    CatSecTracks = 4,
    CatSecNormMasks = 5,
    CatSecFolderNodes = 6,
    CatSecPathSegments = 7,
    CatSecPathOffsets = 8,
    CatSecGenreTable = 9,
    CatSecTrackGenres = 10,
    CatSecMediaTable = 11,
    CatSecTrackMedia = 12,
    CatSecPathIndex = 13,
    CatSecRecordingIndex = 14,
    CatSecBrowseArtists = 15,
    CatSecBrowseArtistAlbums = 16,
    CatSecBrowseAlbums = 17,
    CatSecBrowseSources = 18,
    CatSecBlobPool = 19,
};

struct StringRef {
    std::uint32_t off = 0;
    std::uint32_t len = 0;

    bool empty() const noexcept { return len == 0; }
    bool operator==(const StringRef &) const noexcept = default;
};
static_assert(std::is_trivially_copyable_v<StringRef> && sizeof(StringRef) == 8);

enum TrackFlags : std::uint32_t {
    TrackFlagMpd               = 1u << 0,
    TrackFlagHasLocalFile      = 1u << 1,
    TrackFlagAdHoc             = 1u << 2,
    TrackFlagHasLocalCatalogue = 1u << 3,
    TrackFlagHasUserRating     = 1u << 4,
    TrackFlagHasRadioSummary   = 1u << 5,
    TrackFlagNeverRadio        = 1u << 6,
    TrackFlagNoLearn           = 1u << 7,
    TrackFlagContentPin        = 1u << 8,
    TrackFlagSupportedAudio    = 1u << 9,
    TrackFlagBridged           = 1u << 10,
    TrackFlagPending           = 1u << 11,
    TrackFlagHasMtimeNsec      = 1u << 12,
    TrackFlagHasDevice         = 1u << 13,
    TrackFlagHasInode          = 1u << 14,
    TrackFlagHasCtime          = 1u << 15,
    TrackFlagHasScanError      = 1u << 16,
    TrackFlagMultiMembership   = 1u << 17,
    TrackFlagObservedNeverRadio = 1u << 18,
    TrackFlagObservedNoLearn   = 1u << 19,
};

struct PackedCatalogueMeta {
    std::uint64_t foldVersion = 0;
    std::uint32_t searchCacheFormatVersion = 0;
    std::int32_t schemaVersion = 0;
    std::uint32_t hasBrowseSection = 0;
    std::int64_t catalogueRevision = -1;
    StringRef coreGeneration;
    StringRef coreWriterOrigin;
    StringRef coreScopeDigest;
    StringRef mpdRevision;
};
static_assert(std::is_trivially_copyable_v<PackedCatalogueMeta>);

struct PackedTrack {
    StringRef path;
    StringRef filename;
    StringRef title;
    StringRef artistName;
    StringRef albumArtistName;
    StringRef albumTitle;
    StringRef date;
    StringRef originalDate;
    StringRef fileTitle;
    StringRef fileAlbumArtist;
    StringRef fileAlbumTitle;
    StringRef fileDate;
    StringRef fileOriginalDate;
    StringRef codec;
    StringRef extension;

    StringRef normTitle;
    StringRef normArtist;
    StringRef normAlbumArtist;
    StringRef normAlbum;
    StringRef normFilename;
    StringRef normPath;

    StringRef fileId;
    StringRef observedRecording;
    StringRef recording;
    StringRef canonicalRecording;
    StringRef release;
    StringRef slot;
    StringRef albumKey;
    StringRef artistKey;
    StringRef mbRecordingId;
    StringRef mbReleaseGroupId;

    std::uint32_t albumArtistsOff = 0;
    std::uint32_t albumArtistsLen = 0;
    std::uint32_t sourceLinksOff = 0;
    std::uint32_t sourceLinksLen = 0;
    std::uint32_t playLinksOff = 0;
    std::uint32_t playLinksLen = 0;

    std::uint32_t genresOff = 0;
    std::uint32_t genresLen = 0;
    std::uint32_t mediaOff = 0;
    std::uint32_t mediaLen = 0;

    std::int64_t placementVersion = 0;
    std::int64_t durationMs = 0;
    std::int64_t fileSize = 0;
    std::int64_t fileMtime = 0;
    std::int64_t obsSize = 0;
    std::int64_t obsMtime = 0;
    std::int64_t mtimeNsec = 0;
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::int64_t ctimeSec = 0;
    std::int64_t ctimeNsec = 0;

    std::int32_t trackNumber = 0;
    std::int32_t discNumber = 0;
    std::int32_t fileTrackNumber = 0;
    std::int32_t fileDiscNumber = 0;
    std::int32_t sampleRateHz = 0;
    std::int32_t bitrateKbps = 0;
    std::int32_t channels = 0;
    std::int32_t bitDepth = 0;
    std::int32_t fileRating = Rating::unset;
    std::int32_t effectiveRating = Rating::unset;
    std::int32_t year = 0;
    std::int32_t radioYear = 0;
    std::uint32_t flags = 0;
    std::uint32_t _pad = 0;
};
static_assert(std::is_trivially_copyable_v<PackedTrack>);

struct PackedNormMasks {
    Search::NormMasks masks{};
};
static_assert(std::is_trivially_copyable_v<PackedNormMasks> && sizeof(PackedNormMasks) == 48);

struct PackedFolderNode {
    std::int32_t parent = -1;
    std::uint32_t compOff = 0;
    std::uint32_t compLen = 0;
    std::uint32_t _pad = 0;
    std::uint64_t mask = 0;
};
static_assert(std::is_trivially_copyable_v<PackedFolderNode> && sizeof(PackedFolderNode) == 24);

struct PackedPathSegment {
    std::int32_t leaf = -1;
    std::uint32_t filenameStart = 0;
    std::uint32_t filenameEnd = 0;
    std::uint32_t _pad = 0;
    std::uint64_t filenameMask = 0;
};
static_assert(std::is_trivially_copyable_v<PackedPathSegment> && sizeof(PackedPathSegment) == 24);

struct PackedPathSlot {
    std::uint64_t hash = 0;
    std::uint32_t trackIndex = 0;
    std::uint32_t _pad = 0;
};
static_assert(std::is_trivially_copyable_v<PackedPathSlot> && sizeof(PackedPathSlot) == 16);

struct PackedRecordingSlot {
    std::uint64_t hash = 0;
    StringRef key;
    std::uint32_t trackIndex = 0;
    std::uint32_t _pad = 0;
};
static_assert(std::is_trivially_copyable_v<PackedRecordingSlot> && sizeof(PackedRecordingSlot) == 24);

struct PackedBrowseArtist {
    StringRef key;
    StringRef browseId;
    StringRef name;
    StringRef browseDetail;
    std::int32_t albumCount = 0;
    std::uint32_t albumsOff = 0;
    std::uint32_t albumsLen = 0;
    std::uint32_t _pad = 0;
};
static_assert(std::is_trivially_copyable_v<PackedBrowseArtist>);

struct PackedBrowseAlbum {
    StringRef key;
    StringRef browseId;
    StringRef artistKey;
    StringRef title;
    StringRef albumArtistName;
    StringRef date;
    StringRef originalDate;
    StringRef representativeDir;
    StringRef browseDetail;
    std::int64_t addedMtime = 0;
    std::int32_t trackCount = 0;
    std::uint32_t commonArtistsOff = 0;
    std::uint32_t commonArtistsLen = 0;
    std::uint32_t sourcesOff = 0;
    std::uint32_t sourcesLen = 0;
    std::uint32_t _pad = 0;
};
static_assert(std::is_trivially_copyable_v<PackedBrowseAlbum>);

struct PackedBrowseSource {
    StringRef path;
    StringRef fileId;
    StringRef slot;
    StringRef title;
    StringRef evidence; // offset/length into CatSecBlobPool
    std::int64_t version = 0;
    std::int32_t medium = 0;
    std::int32_t position = 0;
};
static_assert(std::is_trivially_copyable_v<PackedBrowseSource>);

class CatalogueSnapshot;

// Copy-on-write live overlay layered over an immutable CatalogueSnapshot
// for user rating and radio-flag edits before the next background projection refresh.
// Readers pinning Snapshot observe an immutable point-in-time view without torn reads.
class CatalogueDelta final {
public:
    struct RatingEdit {
        int effectiveRating = Rating::unset;
        bool hasUserRating = false;
        std::uint64_t version = 0; // overlay version that added the edit
    };
    struct FlagEdit {
        std::optional<bool> neverRadio;
        std::optional<bool> noLearn;
        std::optional<bool> contentPin;
    };

private:
    struct TransparentHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view s) const noexcept
        {
            return static_cast<std::size_t>(xxh64(s));
        }
        std::size_t operator()(const std::string &s) const noexcept
        {
            return static_cast<std::size_t>(xxh64(std::string_view(s)));
        }
    };
    struct TransparentEq {
        using is_transparent = void;
        bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
    };

    struct State {
        std::unordered_map<std::string, RatingEdit, TransparentHash, TransparentEq> ratingsByPath;
        std::unordered_map<std::string, RatingEdit, TransparentHash, TransparentEq> ratingsByRecording;
        std::unordered_map<std::string, FlagEdit, TransparentHash, TransparentEq> flagsBySubject;
        std::uint64_t version = 0;
        bool empty = true;
    };

public:
    class Snapshot final {
    public:
        Snapshot() = default;
        explicit Snapshot(std::shared_ptr<const State> state) : m_state(std::move(state)) {}

        bool isEmpty() const noexcept { return !m_state || m_state->empty; }
        std::uint64_t version() const noexcept { return m_state ? m_state->version : 0; }

        std::optional<RatingEdit> ratingFor(std::string_view pathUtf8,
                                            std::string_view recordingUtf8,
                                            std::string_view canonicalRecordingUtf8,
                                            std::string_view observedRecordingUtf8) const;
        FlagEdit flagsFor(std::string_view fileIdUtf8,
                          std::string_view recordingUtf8,
                          std::string_view canonicalRecordingUtf8,
                          std::string_view observedRecordingUtf8) const;

    private:
        std::shared_ptr<const State> m_state;
    };

    CatalogueDelta();
    // A private overlay that starts with the edits of another one.
    CatalogueDelta(const CatalogueDelta &other);

    void setRatingByPath(std::string_view pathUtf8, int rating0To100, bool hasUserRating = true);
    void setRatingByRecording(std::string_view recordingUtf8, int rating0To100, bool hasUserRating = true);
    void setFlagBySubject(std::string_view subjectUtf8, std::optional<bool> neverRadio,
                          std::optional<bool> noLearn, std::optional<bool> contentPin);
    // Adds the stored ratings that the snapshot and this overlay do not show yet.
    // Returns whether any row changed.
    // Edits newer than `readAt`, the overlay version before the ratings were
    // read, stay as they are.
    bool applyStoredRatings(const CatalogueSnapshot &snapshot, const Search::StoredRatings &ratings,
                            std::uint64_t readAt = std::numeric_limits<std::uint64_t>::max());
    // Forgets the ratings by path that were set up to the version. Ratings of
    // recordings stay.
    void dropPathRatings(const std::vector<std::string> &paths, std::uint64_t upTo);
    void clear();
    bool clearIfVersion(std::uint64_t expectedVersion);

    Snapshot snapshot() const noexcept;
    bool isEmpty() const noexcept { return snapshot().isEmpty(); }
    std::uint64_t version() const noexcept { return snapshot().version(); }

    std::optional<RatingEdit> ratingFor(std::string_view pathUtf8,
                                        std::string_view recordingUtf8,
                                        std::string_view canonicalRecordingUtf8,
                                        std::string_view observedRecordingUtf8) const;
    FlagEdit flagsFor(std::string_view fileIdUtf8,
                      std::string_view recordingUtf8,
                      std::string_view canonicalRecordingUtf8,
                      std::string_view observedRecordingUtf8) const;

private:
    mutable std::mutex m_writeMutex;
    std::atomic<std::shared_ptr<const State>> m_state;
};

struct CataloguePatch;

// Zero-copy reader over a mapped catalogue.idx snapshot. A patched snapshot
// reads its text from the same file and holds the changed rows in memory.
// All returned std::string_view / std::span views remain valid as long as this
// CatalogueSnapshot (or its underlying MappedSnapshot) stays alive.
class CatalogueSnapshot final {
public:
    static std::shared_ptr<const CatalogueSnapshot> open(const std::string &path,
                                                         std::string_view expectedStamp = {},
                                                         OpenOptions options = {},
                                                         OpenFailure *failureOut = nullptr);

    // Returns the base with the patch applied, or nothing when the result
    // cannot be addressed. The base stays as it is.
    static std::shared_ptr<const CatalogueSnapshot> patched(const std::shared_ptr<const CatalogueSnapshot> &base,
                                                            const CataloguePatch &patch);

    std::string_view stamp() const noexcept { return m_stamp; }
    std::size_t totalBytes() const noexcept { return m_snapshot->totalBytes(); }
    // True while some of the snapshot has no file.
    bool isPatched() const noexcept { return m_patch != nullptr; }
    // Text and evidence added by patches. Replaced rows leave theirs behind.
    std::size_t patchedPoolBytes() const noexcept { return m_moreStrings.size() + m_moreBlobs.size(); }
    const PackedCatalogueMeta &meta() const noexcept { return m_meta; }

    std::string_view coreGeneration() const noexcept { return string(m_meta.coreGeneration); }
    std::string_view coreWriterOrigin() const noexcept { return string(m_meta.coreWriterOrigin); }
    std::string_view coreScopeDigest() const noexcept { return string(m_meta.coreScopeDigest); }
    std::string_view mpdRevision() const noexcept { return string(m_meta.mpdRevision); }
    bool hasBrowseSection() const noexcept { return m_meta.hasBrowseSection != 0; }

    std::size_t trackCount() const noexcept { return m_tracks.size(); }
    std::span<const PackedTrack> tracks() const noexcept { return m_tracks; }
    std::span<const PackedNormMasks> normMasks() const noexcept { return m_normMasks; }
    std::span<const PackedFolderNode> folderNodes() const noexcept { return m_folders; }
    std::span<const PackedPathSegment> pathSegments() const noexcept { return m_pathSegments; }
    std::span<const std::uint32_t> pathOffsets() const noexcept { return m_pathOffsets; }
    std::span<const StringRef> genreTable() const noexcept { return m_genreTable; }
    std::span<const std::uint16_t> trackGenres() const noexcept { return m_trackGenres; }
    std::span<const StringRef> mediaTable() const noexcept { return m_mediaTable; }
    std::span<const std::uint16_t> trackMedia() const noexcept { return m_trackMedia; }

    std::span<const PackedBrowseArtist> browseArtists() const noexcept { return m_browseArtists; }
    std::span<const std::uint32_t> browseArtistAlbums() const noexcept { return m_browseArtistAlbums; }
    std::span<const PackedBrowseAlbum> browseAlbums() const noexcept { return m_browseAlbums; }
    std::span<const PackedBrowseSource> browseSources() const noexcept { return m_browseSources; }

    std::string_view string(StringRef ref) const noexcept;
    std::string_view string(std::uint32_t off, std::uint32_t len) const noexcept;
    std::string str(StringRef ref) const;
    std::vector<std::uint8_t> blob(StringRef ref) const;
    std::span<const std::uint8_t> blobSpan(StringRef ref) const noexcept;
    std::span<const StringRef> stringRefSlice(std::uint32_t off, std::uint32_t len) const noexcept;

    std::optional<std::uint32_t> findFirstTrackByPath(std::string_view pathUtf8) const noexcept;
    void forEachTrackByPath(std::string_view pathUtf8, const std::function<void(std::uint32_t)> &fn) const;
    void forEachTrackByRecording(std::string_view recUtf8, const std::function<void(std::uint32_t)> &fn) const;
    // Visits every row with a stored rating, some more than once.
    void forEachStoredRating(const Search::StoredRatings &ratings,
                             const std::function<void(std::uint32_t, int)> &fn) const;

    std::optional<std::uint32_t> findBrowseArtist(std::string_view keyUtf8) const noexcept;
    std::optional<std::uint32_t> findBrowseAlbum(std::string_view keyUtf8) const noexcept;

    std::vector<std::string> trackFoldedGenres(std::uint32_t index) const;
    std::vector<std::string> trackMediaTags(std::uint32_t index) const;
    Search::SearchRecord materializeSearchRecord(std::uint32_t index,
                                                 std::optional<int> ratingOverride = std::nullopt) const;
    Track materializeTrack(std::uint32_t index, const CatalogueDelta *delta = nullptr) const;
    Track materializeTrack(std::uint32_t index, const CatalogueDelta::Snapshot &delta) const;
    // Materializes a local Track matching file-captured tags (not browse release
    // display overrides) and single-membership binding rules for Radio/Taste/Analysis.
    Track materializeRadioTrack(std::uint32_t index, const CatalogueDelta *delta = nullptr) const;
    Track materializeRadioTrack(std::uint32_t index, const CatalogueDelta::Snapshot &delta) const;
    void resolveRadioFlags(std::uint32_t index, const CatalogueDelta *delta,
                           bool &neverRadio, bool &noLearn, bool &contentPin) const;
    void resolveRadioFlags(std::uint32_t index, const CatalogueDelta::Snapshot &delta,
                           bool &neverRadio, bool &noLearn, bool &contentPin) const;
    // Resolves NeverRadio / NoLearn across the track's full MDM canonical
    // recording / SameAs equivalence group (for radio filtering and taste
    // exclusion), while contentPin stays file-scoped.
    void resolveCanonicalRadioFlags(std::uint32_t index, const CatalogueDelta *delta,
                                    bool &neverRadio, bool &noLearn, bool &contentPin) const;
    void resolveCanonicalRadioFlags(std::uint32_t index, const CatalogueDelta::Snapshot &delta,
                                    bool &neverRadio, bool &noLearn, bool &contentPin) const;
    Artist materializeBrowseArtist(std::uint32_t artistIndex) const;
    Album materializeBrowseAlbum(std::uint32_t albumIndex) const;

    // Writes the snapshot as one file with the same stamp.
    bool write(const std::string &destPath, std::string *errorOut = nullptr) const;

    // Rewrites catalogue.idx atomically applying updated ratings to SecTracks
    // while reusing all other sections verbatim (no SQLite or folding).
    bool writeUpdatedRatings(const std::string &destPath,
                             const std::unordered_map<int, int> &ratingOverrides,
                             const std::function<bool()> &cancelled = {},
                             std::string *errorOut = nullptr) const;

private:
    friend class CataloguePacker;
    struct Patch;

    CatalogueSnapshot() = default;
    bool writeWithTracks(const std::string &destPath, std::span<const PackedTrack> tracks, std::string *errorOut) const;

    std::shared_ptr<const MappedSnapshot> m_snapshot;
    std::shared_ptr<const Patch> m_patch;
    std::string_view m_stamp;
    PackedCatalogueMeta m_meta{};
    // Offsets past the mapped pool continue in the patch's pool.
    std::span<const char> m_strings;
    std::span<const char> m_moreStrings;
    std::span<const StringRef> m_stringRefs;
    std::span<const PackedTrack> m_tracks;
    std::span<const PackedNormMasks> m_normMasks;
    std::span<const PackedFolderNode> m_folders;
    std::span<const PackedPathSegment> m_pathSegments;
    std::span<const std::uint32_t> m_pathOffsets;
    std::span<const StringRef> m_genreTable;
    std::span<const std::uint16_t> m_trackGenres;
    std::span<const StringRef> m_mediaTable;
    std::span<const std::uint16_t> m_trackMedia;
    std::span<const PackedPathSlot> m_pathIndex;
    std::span<const PackedRecordingSlot> m_recordingIndex;
    std::span<const PackedBrowseArtist> m_browseArtists;
    std::span<const std::uint32_t> m_browseArtistAlbums;
    std::span<const PackedBrowseAlbum> m_browseAlbums;
    std::span<const PackedBrowseSource> m_browseSources;
    std::span<const std::uint8_t> m_blobs;
    std::span<const std::uint8_t> m_moreBlobs;
};

struct CatalogueBuildTrack {
    Search::SearchRecord record;
    std::string originalDate;
    std::string fileTitle;
    std::string fileAlbumArtist;
    std::string fileAlbumTitle;
    std::string fileDate;
    std::string fileOriginalDate;
    int fileTrackNumber = 0;
    int fileDiscNumber = 0;
    std::string mbRecordingId;
    std::string mbReleaseGroupId;
    std::vector<std::string> foldedGenres;
    std::vector<std::string> mediaTags;
    int fileRating = Rating::unset;
    bool hasUserRating = false;
    bool hasRadioSummary = false;
    bool neverRadio = false;
    bool noLearn = false;
    bool contentPin = false;
    bool supportedAudio = false;
    bool bridged = false;
    bool pending = false;
    bool hasScanError = false;
    bool multiMembership = false;
    bool observedNeverRadio = false;
    bool observedNoLearn = false;
};

struct CatalogueBuildBrowseSource {
    std::string path;
    std::string fileId;
    std::string slot;
    std::string title;
    std::vector<std::uint8_t> evidence;
    std::int64_t version = 0;
    int medium = 0;
    int position = 0;
};

struct CatalogueBuildBrowseAlbum {
    std::string key;
    Album display;
    std::string artistKey;
    std::vector<std::string> commonAlbumArtists;
    std::vector<CatalogueBuildBrowseSource> sources;
};

struct CatalogueBuildBrowseArtist {
    std::string key;
    Artist display;
    std::vector<std::string> albumKeys;
};

struct CatalogueBuildInput {
    std::uint32_t searchCacheFormatVersion = 0;
    std::uint64_t foldVersion = 0;
    std::int32_t schemaVersion = 0;
    std::int64_t catalogueRevision = -1;
    std::string coreGeneration;
    std::string coreWriterOrigin;
    std::string coreScopeDigest;
    std::string mpdRevision;
    bool hasBrowseSection = false;
    std::vector<CatalogueBuildTrack> tracks;
    std::vector<CatalogueBuildBrowseArtist> browseArtists;
    std::vector<CatalogueBuildBrowseAlbum> browseAlbums;
};

// The rows that differ between two revisions of one catalogue scope.
struct CataloguePatch {
    std::string stamp;
    std::int64_t catalogueRevision = -1;
    // Every row of these files is replaced. The rows of `tracks` belong to
    // them and follow the order of localRowBefore.
    std::vector<std::string> files;
    std::vector<CatalogueBuildTrack> tracks;
    // These albums are replaced as a whole.
    std::vector<std::string> removedAlbums;
    std::vector<CatalogueBuildBrowseAlbum> albums;
    // Artists of any replaced album. albumKeys names albums of this patch.
    // Other albums of the artist stay. An artist without albums is dropped.
    std::vector<CatalogueBuildBrowseArtist> artists;
};

// Local rows precede MPD rows and are ordered by path, file ID and album key.
bool localRowBefore(const CatalogueBuildTrack &a, const CatalogueBuildTrack &b);

// Serializes a prepared CatalogueBuildInput into an atomic mapped projection file.
bool writeCatalogueProjection(const std::string &destPath,
                              std::string_view stamp,
                              const CatalogueBuildInput &input,
                              const std::function<bool()> &cancelled = {},
                              std::string *errorOut = nullptr);

} // namespace muzaiten::projections
