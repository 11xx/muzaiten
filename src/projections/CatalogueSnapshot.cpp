#include "projections/CatalogueSnapshot.h"

#include "search/fold/Fold.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <ranges>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace muzaiten::projections {

namespace {

int parseFourDigitYear(std::string_view date) noexcept
{
    if (date.size() < 4) return 0;
    int y = 0;
    for (int i = 0; i < 4; ++i) {
        const char ch = date[static_cast<std::size_t>(i)];
        if (ch < '0' || ch > '9') return 0;
        y = y * 10 + (ch - '0');
    }
    return y;
}

std::string lowercaseExtension(std::string_view filename, std::string_view path)
{
    const std::string_view name = filename.empty() ? path : filename;
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= name.size()) return {};
    std::string ext(name.substr(dot + 1));
    for (char &ch : ext) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return ext;
}

template <typename T>
std::span<const std::byte> asBytes(const std::vector<T> &vec) noexcept
{
    if (vec.empty()) return {};
    return std::as_bytes(std::span<const T>(vec.data(), vec.size()));
}

class StringPoolBuilder {
public:
    // A pool that continues another one starts at that pool's size.
    explicit StringPoolBuilder(std::size_t start = 0) : m_start(start)
    {
        // Reserve byte 0 as NUL sentinel so empty refs always have {0, 0}.
        if (m_start == 0) m_data.push_back('\0');
    }

    StringRef intern(std::string_view s)
    {
        if (s.empty()) return {0, 0};
        const std::uint64_t h = xxh64(s);
        const auto [first, last] = m_index.equal_range(h);
        for (auto it = first; it != last; ++it) {
            const StringRef ref = it->second;
            if (view(ref) == s) {
                return ref;
            }
        }
        const std::size_t off = m_start + m_data.size();
        if (off > std::numeric_limits<std::uint32_t>::max()
            || s.size() > std::numeric_limits<std::uint32_t>::max() - off) {
            m_overflow = true;
            return {0, 0};
        }
        m_data.insert(m_data.end(), s.begin(), s.end());
        const StringRef ref{static_cast<std::uint32_t>(off), static_cast<std::uint32_t>(s.size())};
        m_index.emplace(h, ref);
        return ref;
    }

    bool overflowed() const noexcept { return m_overflow; }
    const std::vector<char> &bytes() const noexcept { return m_data; }

    std::string_view view(StringRef ref) const noexcept
    {
        const std::size_t off = ref.off - m_start;
        if (ref.len == 0 || ref.off < m_start || off > m_data.size() || ref.len > m_data.size() - off) return {};
        return std::string_view(m_data.data() + off, ref.len);
    }

private:
    std::size_t m_start = 0;
    std::vector<char> m_data;
    std::unordered_multimap<std::uint64_t, StringRef> m_index;
    bool m_overflow = false;
};

struct FolderKey {
    std::int32_t parent = -1;
    StringRef comp;
    bool operator==(const FolderKey &) const noexcept = default;
};

struct FolderKeyHash {
    std::size_t operator()(const FolderKey &k) const noexcept
    {
        const std::uint64_t v = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.parent)) << 32)
            ^ (static_cast<std::uint64_t>(k.comp.off) * 2654435761ull) ^ k.comp.len;
        return static_cast<std::size_t>(v ^ (v >> 33));
    }
};

std::uint64_t maskFromUtf8(std::string_view utf8)
{
    return Search::normCharacterMask(utf8);
}

bool validStringRef(StringRef ref, std::size_t poolSize) noexcept
{
    return ref.len == 0 || (ref.off <= poolSize && ref.len <= poolSize - ref.off);
}

bool validRange(std::uint32_t off, std::uint32_t len, std::size_t tableSize) noexcept
{
    return len == 0 || (off <= tableSize && len <= tableSize - off);
}

} // namespace

// ---- CatalogueDelta --------------------------------------------------------

CatalogueDelta::CatalogueDelta()
    : m_state(std::make_shared<const State>())
{
}

CatalogueDelta::CatalogueDelta(const CatalogueDelta &other)
    : m_state(other.m_state.load(std::memory_order_acquire))
{
}

CatalogueDelta::Snapshot CatalogueDelta::snapshot() const noexcept
{
    return Snapshot(m_state.load(std::memory_order_acquire));
}

void CatalogueDelta::setRatingByPath(std::string_view pathUtf8, int rating0To100, bool hasUserRating)
{
    if (pathUtf8.empty()) return;
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    auto next = std::make_shared<State>(*prev);
    ++next->version;
    next->ratingsByPath.insert_or_assign(std::string(pathUtf8), RatingEdit{rating0To100, hasUserRating, next->version});
    next->empty = false;
    m_state.store(std::move(next), std::memory_order_release);
}

void CatalogueDelta::setRatingByRecording(std::string_view recordingUtf8, int rating0To100, bool hasUserRating)
{
    if (recordingUtf8.empty()) return;
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    auto next = std::make_shared<State>(*prev);
    ++next->version;
    next->ratingsByRecording.insert_or_assign(std::string(recordingUtf8), RatingEdit{rating0To100, hasUserRating, next->version});
    next->empty = false;
    m_state.store(std::move(next), std::memory_order_release);
}

void CatalogueDelta::setFlagBySubject(std::string_view subjectUtf8, std::optional<bool> neverRadio,
                                      std::optional<bool> noLearn, std::optional<bool> contentPin)
{
    if (subjectUtf8.empty()) return;
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    auto next = std::make_shared<State>(*prev);
    auto &edit = next->flagsBySubject[std::string(subjectUtf8)];
    if (neverRadio) edit.neverRadio = *neverRadio;
    if (noLearn) edit.noLearn = *noLearn;
    if (contentPin) edit.contentPin = *contentPin;
    next->empty = false;
    ++next->version;
    m_state.store(std::move(next), std::memory_order_release);
}

bool CatalogueDelta::applyStoredRatings(const CatalogueSnapshot &snapshot, const Search::StoredRatings &ratings,
                                        std::uint64_t readAt)
{
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    const Snapshot shown(prev);
    const auto tracks = snapshot.tracks();
    std::shared_ptr<State> next;
    snapshot.forEachStoredRating(ratings, [&](std::uint32_t row, int rating) {
        const PackedTrack &track = tracks[row];
        const std::string_view path = snapshot.string(track.path);
        const auto edit = shown.ratingFor(path, snapshot.string(track.recording),
            snapshot.string(track.canonicalRecording), snapshot.string(track.observedRecording));
        if ((edit ? edit->effectiveRating : track.effectiveRating) == rating || (edit && edit->version > readAt)) return;
        if (!next) {
            next = std::make_shared<State>(*prev);
            ++next->version;
            next->empty = false;
        }
        next->ratingsByPath.insert_or_assign(std::string(path), RatingEdit{rating, true, next->version});
    });
    if (!next) return false;
    m_state.store(std::move(next), std::memory_order_release);
    return true;
}

void CatalogueDelta::dropPathRatings(const std::vector<std::string> &paths, std::uint64_t upTo)
{
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    std::shared_ptr<State> next;
    for (const auto &path : paths) {
        const auto held = prev->ratingsByPath.find(path);
        if (held == prev->ratingsByPath.end() || held->second.version > upTo) continue;
        if (!next) next = std::make_shared<State>(*prev);
        next->ratingsByPath.erase(path);
    }
    if (!next) return;
    ++next->version;
    next->empty = next->ratingsByPath.empty() && next->ratingsByRecording.empty() && next->flagsBySubject.empty();
    m_state.store(std::move(next), std::memory_order_release);
}

void CatalogueDelta::clear()
{
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    auto next = std::make_shared<State>();
    next->version = prev->version + 1;
    next->empty = true;
    m_state.store(std::move(next), std::memory_order_release);
}

bool CatalogueDelta::clearIfVersion(std::uint64_t expectedVersion)
{
    std::scoped_lock lock(m_writeMutex);
    const auto prev = m_state.load(std::memory_order_relaxed);
    if (prev->version != expectedVersion) {
        return false;
    }
    auto next = std::make_shared<State>();
    next->version = prev->version + 1;
    next->empty = true;
    m_state.store(std::move(next), std::memory_order_release);
    return true;
}

std::optional<CatalogueDelta::RatingEdit> CatalogueDelta::Snapshot::ratingFor(
    std::string_view pathUtf8,
    std::string_view recordingUtf8,
    std::string_view canonicalRecordingUtf8,
    std::string_view observedRecordingUtf8) const
{
    if (!m_state || m_state->empty) return std::nullopt;
    // The later edit wins: an older one may have reached this file by its path
    // before another file of the same recording was rated.
    std::optional<RatingEdit> found;
    if (!pathUtf8.empty()) {
        if (const auto it = m_state->ratingsByPath.find(pathUtf8); it != m_state->ratingsByPath.end()) {
            found = it->second;
        }
    }
    for (const std::string_view rec : {recordingUtf8, canonicalRecordingUtf8, observedRecordingUtf8}) {
        if (rec.empty()) continue;
        if (const auto it = m_state->ratingsByRecording.find(rec); it != m_state->ratingsByRecording.end()) {
            if (!found || it->second.version > found->version) found = it->second;
            break;
        }
    }
    return found;
}

CatalogueDelta::FlagEdit CatalogueDelta::Snapshot::flagsFor(
    std::string_view fileIdUtf8,
    std::string_view recordingUtf8,
    std::string_view canonicalRecordingUtf8,
    std::string_view observedRecordingUtf8) const
{
    FlagEdit out;
    if (!m_state || m_state->empty) return out;
    if (!fileIdUtf8.empty()) {
        if (const auto it = m_state->flagsBySubject.find(fileIdUtf8); it != m_state->flagsBySubject.end()) {
            if (it->second.contentPin) out.contentPin = it->second.contentPin;
        }
    }
    for (const std::string_view rec : {observedRecordingUtf8, recordingUtf8, canonicalRecordingUtf8}) {
        if (rec.empty()) continue;
        if (const auto it = m_state->flagsBySubject.find(rec); it != m_state->flagsBySubject.end()) {
            if (it->second.neverRadio) {
                if (!out.neverRadio || *it->second.neverRadio) out.neverRadio = it->second.neverRadio;
            }
            if (it->second.noLearn) {
                if (!out.noLearn || *it->second.noLearn) out.noLearn = it->second.noLearn;
            }
        }
    }
    return out;
}

std::optional<CatalogueDelta::RatingEdit> CatalogueDelta::ratingFor(
    std::string_view pathUtf8,
    std::string_view recordingUtf8,
    std::string_view canonicalRecordingUtf8,
    std::string_view observedRecordingUtf8) const
{
    return snapshot().ratingFor(pathUtf8, recordingUtf8, canonicalRecordingUtf8, observedRecordingUtf8);
}

CatalogueDelta::FlagEdit CatalogueDelta::flagsFor(
    std::string_view fileIdUtf8,
    std::string_view recordingUtf8,
    std::string_view canonicalRecordingUtf8,
    std::string_view observedRecordingUtf8) const
{
    return snapshot().flagsFor(fileIdUtf8, recordingUtf8, canonicalRecordingUtf8, observedRecordingUtf8);
}

// ---- CatalogueSnapshot -----------------------------------------------------

std::shared_ptr<const CatalogueSnapshot> CatalogueSnapshot::open(const std::string &path,
                                                                 std::string_view expectedStamp,
                                                                 OpenOptions options,
                                                                 OpenFailure *failureOut)
{
    if (!expectedStamp.empty()) options.expectedStamp = expectedStamp;
    auto opened = openMappedProjection(path, kCatalogueMagic, kCatalogueFormatVersion, options);
    if (failureOut) *failureOut = opened.failure;
    if (!opened) return nullptr;

    const auto &snap = *opened.snapshot;
    const auto metaSpan = snap.sectionAs<PackedCatalogueMeta>(CatSecMeta);
    const auto strings = snap.sectionAs<char>(CatSecStrings);
    const auto stringRefs = snap.sectionAs<StringRef>(CatSecStringRefs);
    const auto tracks = snap.sectionAs<PackedTrack>(CatSecTracks);
    const auto normMasks = snap.sectionAs<PackedNormMasks>(CatSecNormMasks);
    const auto folders = snap.sectionAs<PackedFolderNode>(CatSecFolderNodes);
    const auto pathSegments = snap.sectionAs<PackedPathSegment>(CatSecPathSegments);
    const auto pathOffsets = snap.sectionAs<std::uint32_t>(CatSecPathOffsets);
    const auto genreTable = snap.sectionAs<StringRef>(CatSecGenreTable);
    const auto trackGenres = snap.sectionAs<std::uint16_t>(CatSecTrackGenres);
    const auto mediaTable = snap.sectionAs<StringRef>(CatSecMediaTable);
    const auto trackMedia = snap.sectionAs<std::uint16_t>(CatSecTrackMedia);
    const auto pathIndex = snap.sectionAs<PackedPathSlot>(CatSecPathIndex);
    const auto recIndex = snap.sectionAs<PackedRecordingSlot>(CatSecRecordingIndex);
    const auto browseArtists = snap.sectionAs<PackedBrowseArtist>(CatSecBrowseArtists);
    const auto browseArtistAlbums = snap.sectionAs<std::uint32_t>(CatSecBrowseArtistAlbums);
    const auto browseAlbums = snap.sectionAs<PackedBrowseAlbum>(CatSecBrowseAlbums);
    const auto browseSources = snap.sectionAs<PackedBrowseSource>(CatSecBrowseSources);
    const auto blobs = snap.sectionAs<std::uint8_t>(CatSecBlobPool);

    if (!metaSpan || metaSpan->size() != 1 || !strings || !stringRefs || !tracks || !normMasks
        || !folders || !pathSegments || !pathOffsets || !genreTable || !trackGenres
        || !mediaTable || !trackMedia || !pathIndex || !recIndex
        || !browseArtists || !browseArtistAlbums || !browseAlbums || !browseSources || !blobs) {
        if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
        return nullptr;
    }

    const std::size_t n = tracks->size();
    if (normMasks->size() != n || pathOffsets->size() != n + 1 || pathIndex->size() != n) {
        if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
        return nullptr;
    }
    if ((*pathOffsets)[0] != 0 || (*pathOffsets)[n] != pathSegments->size()) {
        if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
        return nullptr;
    }
    for (std::size_t i = 0; i < n; ++i) {
        if ((*pathOffsets)[i] > (*pathOffsets)[i + 1]) {
            if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
            return nullptr;
        }
    }
    for (std::size_t f = 0; f < folders->size(); ++f) {
        const std::int32_t parent = (*folders)[f].parent;
        if (parent < -1 || (parent >= 0 && static_cast<std::size_t>(parent) >= f)) {
            if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
            return nullptr;
        }
    }
    for (const PackedPathSegment &seg : *pathSegments) {
        if (seg.leaf < -1 || (seg.leaf >= 0 && static_cast<std::size_t>(seg.leaf) >= folders->size())
            || seg.filenameStart > seg.filenameEnd) {
            if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
            return nullptr;
        }
    }

    const PackedCatalogueMeta &meta = (*metaSpan)[0];
    const std::size_t strSize = strings->size();
    if (!validStringRef(meta.coreGeneration, strSize)
        || !validStringRef(meta.coreWriterOrigin, strSize)
        || !validStringRef(meta.coreScopeDigest, strSize)
        || !validStringRef(meta.mpdRevision, strSize)) {
        if (failureOut) *failureOut = OpenFailure::CorruptSectionTable;
        return nullptr;
    }

    std::shared_ptr<CatalogueSnapshot> out(new CatalogueSnapshot());
    out->m_snapshot = std::move(opened.snapshot);
    out->m_stamp = out->m_snapshot->stamp();
    out->m_meta = meta;
    out->m_strings = *strings;
    out->m_stringRefs = *stringRefs;
    out->m_tracks = *tracks;
    out->m_normMasks = *normMasks;
    out->m_folders = *folders;
    out->m_pathSegments = *pathSegments;
    out->m_pathOffsets = *pathOffsets;
    out->m_genreTable = *genreTable;
    out->m_trackGenres = *trackGenres;
    out->m_mediaTable = *mediaTable;
    out->m_trackMedia = *trackMedia;
    out->m_pathIndex = *pathIndex;
    out->m_recordingIndex = *recIndex;
    out->m_browseArtists = *browseArtists;
    out->m_browseArtistAlbums = *browseArtistAlbums;
    out->m_browseAlbums = *browseAlbums;
    out->m_browseSources = *browseSources;
    out->m_blobs = *blobs;
    return out;
}

std::string_view CatalogueSnapshot::string(StringRef ref) const noexcept
{
    return string(ref.off, ref.len);
}

std::string_view CatalogueSnapshot::string(std::uint32_t off, std::uint32_t len) const noexcept
{
    auto pool = m_strings;
    if (off >= pool.size() && !m_moreStrings.empty()) {
        off -= static_cast<std::uint32_t>(pool.size());
        pool = m_moreStrings;
    }
    if (len == 0 || off > pool.size() || len > pool.size() - off) return {};
    return std::string_view(pool.data() + off, len);
}

std::string CatalogueSnapshot::str(StringRef ref) const
{
    return std::string(string(ref));
}

std::vector<std::uint8_t> CatalogueSnapshot::blob(StringRef ref) const
{
    const auto sp = blobSpan(ref);
    return std::vector<std::uint8_t>(sp.begin(), sp.end());
}

std::span<const std::uint8_t> CatalogueSnapshot::blobSpan(StringRef ref) const noexcept
{
    auto pool = m_blobs;
    std::size_t off = ref.off;
    if (off >= pool.size() && !m_moreBlobs.empty()) {
        off -= pool.size();
        pool = m_moreBlobs;
    }
    if (ref.len == 0 || off > pool.size() || ref.len > pool.size() - off) return {};
    return pool.subspan(off, ref.len);
}

std::span<const StringRef> CatalogueSnapshot::stringRefSlice(std::uint32_t off, std::uint32_t len) const noexcept
{
    if (!validRange(off, len, m_stringRefs.size())) return {};
    return m_stringRefs.subspan(off, len);
}

std::optional<std::uint32_t> CatalogueSnapshot::findFirstTrackByPath(std::string_view pathUtf8) const noexcept
{
    if (m_pathIndex.empty() || pathUtf8.empty()) return std::nullopt;
    const std::uint64_t h = xxh64(pathUtf8);
    auto it = std::lower_bound(m_pathIndex.begin(), m_pathIndex.end(), h,
        [](const PackedPathSlot &slot, std::uint64_t target) { return slot.hash < target; });
    while (it != m_pathIndex.end() && it->hash == h) {
        if (it->trackIndex < m_tracks.size()) {
            const std::string_view candidate = string(m_tracks[it->trackIndex].path);
            if (candidate == pathUtf8) return it->trackIndex;
            if (candidate > pathUtf8) break;
        }
        ++it;
    }
    return std::nullopt;
}

void CatalogueSnapshot::forEachTrackByPath(std::string_view pathUtf8,
                                           const std::function<void(std::uint32_t)> &fn) const
{
    if (m_pathIndex.empty() || pathUtf8.empty() || !fn) return;
    const std::uint64_t h = xxh64(pathUtf8);
    auto it = std::lower_bound(m_pathIndex.begin(), m_pathIndex.end(), h,
        [](const PackedPathSlot &slot, std::uint64_t target) { return slot.hash < target; });
    while (it != m_pathIndex.end() && it->hash == h) {
        if (it->trackIndex < m_tracks.size()) {
            const std::string_view candidate = string(m_tracks[it->trackIndex].path);
            if (candidate == pathUtf8) {
                fn(it->trackIndex);
            } else if (candidate > pathUtf8) {
                break;
            }
        }
        ++it;
    }
}

void CatalogueSnapshot::forEachTrackByRecording(std::string_view recUtf8,
                                                const std::function<void(std::uint32_t)> &fn) const
{
    if (m_recordingIndex.empty() || recUtf8.empty() || !fn) return;
    const std::uint64_t h = xxh64(recUtf8);
    auto it = std::lower_bound(m_recordingIndex.begin(), m_recordingIndex.end(), h,
        [](const PackedRecordingSlot &slot, std::uint64_t target) { return slot.hash < target; });
    while (it != m_recordingIndex.end() && it->hash == h) {
        const std::string_view candidate = string(it->key);
        if (candidate == recUtf8) {
            if (it->trackIndex < m_tracks.size()) fn(it->trackIndex);
        } else if (candidate > recUtf8) {
            break;
        }
        ++it;
    }
}

void CatalogueSnapshot::forEachStoredRating(const Search::StoredRatings &ratings,
                                            const std::function<void(std::uint32_t, int)> &fn) const
{
    if (!fn) return;
    for (const auto &[recording, unused] : ratings) {
        forEachTrackByRecording(recording, [&](std::uint32_t row) {
            const PackedTrack &track = m_tracks[row];
            if (const auto rating = Search::storedRating(ratings, string(track.recording),
                                                         string(track.observedRecording))) {
                fn(row, *rating);
            }
        });
    }
}

std::optional<std::uint32_t> CatalogueSnapshot::findBrowseArtist(std::string_view keyUtf8) const noexcept
{
    if (m_browseArtists.empty() || keyUtf8.empty()) return std::nullopt;
    auto it = std::lower_bound(m_browseArtists.begin(), m_browseArtists.end(), keyUtf8,
        [this](const PackedBrowseArtist &a, std::string_view key) { return string(a.key) < key; });
    if (it != m_browseArtists.end() && string(it->key) == keyUtf8) {
        return static_cast<std::uint32_t>(it - m_browseArtists.begin());
    }
    return std::nullopt;
}

std::optional<std::uint32_t> CatalogueSnapshot::findBrowseAlbum(std::string_view keyUtf8) const noexcept
{
    if (m_browseAlbums.empty() || keyUtf8.empty()) return std::nullopt;
    auto it = std::lower_bound(m_browseAlbums.begin(), m_browseAlbums.end(), keyUtf8,
        [this](const PackedBrowseAlbum &a, std::string_view key) { return string(a.key) < key; });
    if (it != m_browseAlbums.end() && string(it->key) == keyUtf8) {
        return static_cast<std::uint32_t>(it - m_browseAlbums.begin());
    }
    return std::nullopt;
}

std::vector<std::string> CatalogueSnapshot::trackFoldedGenres(std::uint32_t index) const
{
    std::vector<std::string> out;
    if (index >= m_tracks.size()) return out;
    const PackedTrack &tr = m_tracks[index];
    if (!validRange(tr.genresOff, tr.genresLen, m_trackGenres.size())) return out;
    out.reserve(tr.genresLen);
    for (std::uint32_t i = 0; i < tr.genresLen; ++i) {
        const std::uint16_t gid = m_trackGenres[tr.genresOff + i];
        if (gid < m_genreTable.size()) out.push_back(str(m_genreTable[gid]));
    }
    return out;
}

std::vector<std::string> CatalogueSnapshot::trackMediaTags(std::uint32_t index) const
{
    std::vector<std::string> out;
    if (index >= m_tracks.size()) return out;
    const PackedTrack &tr = m_tracks[index];
    if (!validRange(tr.mediaOff, tr.mediaLen, m_trackMedia.size())) return out;
    out.reserve(tr.mediaLen);
    for (std::uint32_t i = 0; i < tr.mediaLen; ++i) {
        const std::uint16_t mid = m_trackMedia[tr.mediaOff + i];
        if (mid < m_mediaTable.size()) out.push_back(str(m_mediaTable[mid]));
    }
    return out;
}

Search::SearchRecord CatalogueSnapshot::materializeSearchRecord(std::uint32_t index,
                                                                std::optional<int> ratingOverride) const
{
    Search::SearchRecord r;
    if (index >= m_tracks.size()) return r;
    const PackedTrack &tr = m_tracks[index];
    r.title = str(tr.title);
    r.artistName = str(tr.artistName);
    r.albumArtistName = str(tr.albumArtistName);
    r.albumTitle = str(tr.albumTitle);
    r.date = str(tr.date);
    r.filename = str(tr.filename);
    r.path = str(tr.path);

    r.normTitle = str(tr.normTitle);
    r.normArtist = str(tr.normArtist);
    r.normAlbumArtist = str(tr.normAlbumArtist);
    r.normAlbum = str(tr.normAlbum);
    r.normFilename = str(tr.normFilename);
    r.normPath = str(tr.normPath);

    r.durationMs = tr.durationMs;
    r.rating0To100 = ratingOverride ? *ratingOverride : tr.effectiveRating;
    r.sampleRateHz = tr.sampleRateHz;
    r.bitrateKbps = tr.bitrateKbps;
    r.channels = tr.channels;
    r.bitDepth = tr.bitDepth;
    r.codec = str(tr.codec);

    r.trackNumber = tr.trackNumber;
    r.discNumber = tr.discNumber;
    r.fileMtime = tr.fileMtime;
    r.fileSize = tr.fileSize;
    r.source = (tr.flags & TrackFlagMpd) ? Search::TrackSource::Mpd : Search::TrackSource::Local;

    if (tr.flags & TrackFlagHasLocalFile) {
        LocalFileIdentity lf;
        lf.id = str(tr.fileId);
        lf.placementVersion = tr.placementVersion;
        lf.adHoc = (tr.flags & TrackFlagAdHoc) != 0;
        lf.observed.signature.size = tr.obsSize;
        lf.observed.signature.mtimeSeconds = tr.obsMtime;
        if (tr.flags & TrackFlagHasMtimeNsec) {
            lf.observed.signature.mtimeNanoseconds = static_cast<int>(tr.mtimeNsec);
        }
        lf.observed.device = tr.device;
        lf.observed.inode = tr.inode;
        lf.observed.ctimeSeconds = tr.ctimeSec;
        lf.observed.ctimeNanoseconds = static_cast<int>(tr.ctimeNsec);
        r.localFile = std::move(lf);
    }

    if (tr.flags & TrackFlagHasLocalCatalogue) {
        LocalCatalogueIdentity lc;
        lc.artistKey = str(tr.artistKey);
        lc.albumKey = str(tr.albumKey);
        lc.release = str(tr.release);
        lc.slot = str(tr.slot);
        lc.recording = str(tr.recording);
        lc.canonicalRecording = str(tr.canonicalRecording);
        lc.observedRecording = str(tr.observedRecording);
        const auto copyList = [this](std::uint32_t off, std::uint32_t len) {
            std::vector<std::string> list;
            const auto refs = stringRefSlice(off, len);
            list.reserve(refs.size());
            for (const StringRef ref : refs) list.push_back(str(ref));
            return list;
        };
        lc.albumArtists = copyList(tr.albumArtistsOff, tr.albumArtistsLen);
        lc.sourceLinks = copyList(tr.sourceLinksOff, tr.sourceLinksLen);
        lc.playLinks = copyList(tr.playLinksOff, tr.playLinksLen);
        r.localCatalogue = std::move(lc);
    }
    return r;
}

Track CatalogueSnapshot::materializeTrack(std::uint32_t index, const CatalogueDelta::Snapshot &delta) const
{
    Track t;
    if (index >= m_tracks.size()) return t;
    const PackedTrack &tr = m_tracks[index];
    std::optional<int> ratingOverride;
    bool hasUserRating = (tr.flags & TrackFlagHasUserRating) != 0;
    if (!delta.isEmpty()) {
        if (const auto edit = delta.ratingFor(string(tr.path), string(tr.recording),
                                              string(tr.canonicalRecording), string(tr.observedRecording))) {
            ratingOverride = edit->effectiveRating;
            hasUserRating = edit->hasUserRating;
        }
    }
    const Search::SearchRecord rec = materializeSearchRecord(index, ratingOverride);
    t = Search::trackFromRecord(rec);
    t.originalDate = str(tr.originalDate);
    t.rating0To100 = tr.fileRating;
    t.effectiveRating0To100 = ratingOverride ? *ratingOverride : tr.effectiveRating;
    t.hasUserRating = hasUserRating;
    t.musicBrainz.recordingId = str(tr.mbRecordingId);
    t.musicBrainz.releaseGroupId = str(tr.mbReleaseGroupId);
    return t;
}

Track CatalogueSnapshot::materializeTrack(std::uint32_t index, const CatalogueDelta *delta) const
{
    return materializeTrack(index, delta ? delta->snapshot() : CatalogueDelta::Snapshot{});
}

Track CatalogueSnapshot::materializeRadioTrack(std::uint32_t index, const CatalogueDelta::Snapshot &delta) const
{
    Track t = materializeTrack(index, delta);
    if (index >= m_tracks.size()) return t;
    const PackedTrack &tr = m_tracks[index];
    if (tr.flags & TrackFlagHasRadioSummary) {
        t.title = str(tr.fileTitle);
        t.albumArtistName = str(tr.fileAlbumArtist);
        t.albumTitle = str(tr.fileAlbumTitle);
        t.date = str(tr.fileDate);
        t.originalDate = str(tr.fileOriginalDate);
        t.trackNumber = tr.fileTrackNumber;
        t.discNumber = tr.fileDiscNumber;
    }
    if (t.localCatalogue) {
        auto &lc = *t.localCatalogue;
        const bool multi = (tr.flags & TrackFlagMultiMembership) != 0;
        if (multi) {
            lc.recording = lc.observedRecording;
            lc.canonicalRecording = lc.observedRecording;
            lc.release.clear();
            lc.slot.clear();
            lc.sourceLinks.clear();
            lc.playLinks.clear();
            lc.albumKey = t.localFile ? t.localFile->id : std::string{};
        } else if (lc.slot.empty()) {
            lc.release.clear();
            lc.albumKey = t.localFile ? t.localFile->id : std::string{};
        } else if (lc.albumKey.empty()) {
            lc.albumKey = lc.release;
        }
    }
    return t;
}

Track CatalogueSnapshot::materializeRadioTrack(std::uint32_t index, const CatalogueDelta *delta) const
{
    return materializeRadioTrack(index, delta ? delta->snapshot() : CatalogueDelta::Snapshot{});
}

void CatalogueSnapshot::resolveRadioFlags(std::uint32_t index, const CatalogueDelta::Snapshot &delta,
                                          bool &neverRadio, bool &noLearn, bool &contentPin) const
{
    neverRadio = false;
    noLearn = false;
    contentPin = false;
    if (index >= m_tracks.size()) return;
    const PackedTrack &tr = m_tracks[index];
    neverRadio = (tr.flags & TrackFlagObservedNeverRadio) != 0;
    noLearn = (tr.flags & TrackFlagObservedNoLearn) != 0;
    contentPin = (tr.flags & TrackFlagContentPin) != 0;
    if (!delta.isEmpty()) {
        const auto edit = delta.flagsFor(string(tr.fileId), string(tr.recording),
                                         string(tr.canonicalRecording), string(tr.observedRecording));
        if (edit.neverRadio) neverRadio = *edit.neverRadio;
        if (edit.noLearn) noLearn = *edit.noLearn;
        if (edit.contentPin) contentPin = *edit.contentPin;
    }
}

void CatalogueSnapshot::resolveRadioFlags(std::uint32_t index, const CatalogueDelta *delta,
                                          bool &neverRadio, bool &noLearn, bool &contentPin) const
{
    resolveRadioFlags(index, delta ? delta->snapshot() : CatalogueDelta::Snapshot{},
                      neverRadio, noLearn, contentPin);
}

void CatalogueSnapshot::resolveCanonicalRadioFlags(std::uint32_t index, const CatalogueDelta::Snapshot &delta,
                                                   bool &neverRadio, bool &noLearn, bool &contentPin) const
{
    neverRadio = false;
    noLearn = false;
    contentPin = false;
    if (index >= m_tracks.size()) return;
    const PackedTrack &tr = m_tracks[index];
    neverRadio = (tr.flags & TrackFlagNeverRadio) != 0;
    noLearn = (tr.flags & TrackFlagNoLearn) != 0;
    contentPin = (tr.flags & TrackFlagContentPin) != 0;
    if (!delta.isEmpty()) {
        const auto edit = delta.flagsFor(string(tr.fileId), string(tr.recording),
                                         string(tr.canonicalRecording), string(tr.observedRecording));
        if (edit.neverRadio) neverRadio = *edit.neverRadio;
        if (edit.noLearn) noLearn = *edit.noLearn;
        if (edit.contentPin) contentPin = *edit.contentPin;
    }
}

void CatalogueSnapshot::resolveCanonicalRadioFlags(std::uint32_t index, const CatalogueDelta *delta,
                                                   bool &neverRadio, bool &noLearn, bool &contentPin) const
{
    resolveCanonicalRadioFlags(index, delta ? delta->snapshot() : CatalogueDelta::Snapshot{},
                               neverRadio, noLearn, contentPin);
}

Artist CatalogueSnapshot::materializeBrowseArtist(std::uint32_t artistIndex) const
{
    Artist a;
    if (artistIndex >= m_browseArtists.size()) return a;
    const PackedBrowseArtist &src = m_browseArtists[artistIndex];
    a.browseId = str(src.browseId);
    a.name = str(src.name);
    a.browseDetail = str(src.browseDetail);
    a.albumCount = src.albumCount;
    return a;
}

Album CatalogueSnapshot::materializeBrowseAlbum(std::uint32_t albumIndex) const
{
    Album a;
    if (albumIndex >= m_browseAlbums.size()) return a;
    const PackedBrowseAlbum &src = m_browseAlbums[albumIndex];
    a.browseId = str(src.browseId);
    a.title = str(src.title);
    a.albumArtistName = str(src.albumArtistName);
    a.date = str(src.date);
    a.originalDate = str(src.originalDate);
    a.representativeDir = str(src.representativeDir);
    a.browseDetail = str(src.browseDetail);
    a.addedMtime = src.addedMtime;
    a.trackCount = src.trackCount;
    return a;
}

bool CatalogueSnapshot::writeUpdatedRatings(const std::string &destPath,
                                            const std::unordered_map<int, int> &ratingOverrides,
                                            const std::function<bool()> &cancelled,
                                            std::string *errorOut) const
{
    if (cancelled && cancelled()) return false;
    std::vector<PackedTrack> updatedTracks(m_tracks.begin(), m_tracks.end());
    for (const auto &[idx, val] : ratingOverrides) {
        if (cancelled && cancelled()) return false;
        if (idx < 0 || static_cast<std::size_t>(idx) >= updatedTracks.size()) continue;
        updatedTracks[static_cast<std::size_t>(idx)].effectiveRating = val;
        updatedTracks[static_cast<std::size_t>(idx)].flags |= TrackFlagHasUserRating;
    }
    if (cancelled && cancelled()) return false;

    return writeWithTracks(destPath, updatedTracks, errorOut);
}

bool CatalogueSnapshot::write(const std::string &destPath, std::string *errorOut) const
{
    return writeWithTracks(destPath, m_tracks, errorOut);
}

bool CatalogueSnapshot::writeWithTracks(const std::string &destPath, std::span<const PackedTrack> tracks,
                                        std::string *errorOut) const
{
    const std::array<SectionSpec, 19> sections = {{
        {CatSecMeta, 8, std::as_bytes(std::span(&m_meta, 1))},
        {CatSecStrings, 8, std::as_bytes(m_strings), std::as_bytes(m_moreStrings)},
        {CatSecStringRefs, 8, std::as_bytes(m_stringRefs)},
        {CatSecTracks, 8, std::as_bytes(tracks)},
        {CatSecNormMasks, 8, std::as_bytes(m_normMasks)},
        {CatSecFolderNodes, 8, std::as_bytes(m_folders)},
        {CatSecPathSegments, 8, std::as_bytes(m_pathSegments)},
        {CatSecPathOffsets, 8, std::as_bytes(m_pathOffsets)},
        {CatSecGenreTable, 8, std::as_bytes(m_genreTable)},
        {CatSecTrackGenres, 8, std::as_bytes(m_trackGenres)},
        {CatSecMediaTable, 8, std::as_bytes(m_mediaTable)},
        {CatSecTrackMedia, 8, std::as_bytes(m_trackMedia)},
        {CatSecPathIndex, 8, std::as_bytes(m_pathIndex)},
        {CatSecRecordingIndex, 8, std::as_bytes(m_recordingIndex)},
        {CatSecBrowseArtists, 8, std::as_bytes(m_browseArtists)},
        {CatSecBrowseArtistAlbums, 8, std::as_bytes(m_browseArtistAlbums)},
        {CatSecBrowseAlbums, 8, std::as_bytes(m_browseAlbums)},
        {CatSecBrowseSources, 8, std::as_bytes(m_browseSources)},
        {CatSecBlobPool, 8, std::as_bytes(m_blobs), std::as_bytes(m_moreBlobs)},
    }};
    return writeMappedProjection(destPath, kCatalogueMagic, kCatalogueFormatVersion, m_stamp, sections, errorOut);
}

// Packs build rows into the arrays of a projection file. Given a base, pools
// and tables continue those of the base, and row arrays hold the new rows only.
class CataloguePacker {
public:
    explicit CataloguePacker(const CatalogueSnapshot *base = nullptr)
        : strings(base ? base->m_strings.size() + base->m_moreStrings.size() : 0)
        , blobStart(base ? base->m_blobs.size() + base->m_moreBlobs.size() : 0)
        , heldFolders(base ? base->m_folders.size() : 0)
        , m_base(base)
    {
        pathOffsets.push_back(0);
        if (!base) return;
        const auto copy = [](const auto &from, auto &to) { to.assign(from.begin(), from.end()); };
        copy(base->m_stringRefs, stringRefs);
        copy(base->m_folders, folders);
        copy(base->m_genreTable, genreTable);
        copy(base->m_trackGenres, trackGenres);
        copy(base->m_mediaTable, mediaTable);
        copy(base->m_trackMedia, trackMedia);
        for (std::size_t i = 0; i < genreTable.size(); ++i)
            genreLookup.emplace(base->string(genreTable[i]), static_cast<std::uint16_t>(i));
        for (std::size_t i = 0; i < mediaTable.size(); ++i)
            mediaLookup.emplace(base->string(mediaTable[i]), static_cast<std::uint16_t>(i));
    }

    void addTrack(const CatalogueBuildTrack &src);
    void addAlbum(const CatalogueBuildBrowseAlbum &srcAlb);
    void sortIndexes();

    // Applies a patch. The packer must hold the base and nothing else.
    std::shared_ptr<const CatalogueSnapshot> patch(const std::shared_ptr<const CatalogueSnapshot> &base,
                                                   const CataloguePatch &change);

    StringPoolBuilder strings;
    std::vector<StringRef> stringRefs;
    std::vector<PackedTrack> tracks;
    std::vector<PackedNormMasks> normMasks;
    std::vector<PackedFolderNode> folders;
    std::unordered_map<FolderKey, std::int32_t, FolderKeyHash> folderIds;
    std::vector<PackedPathSegment> pathSegments;
    std::vector<std::uint32_t> pathOffsets;
    std::vector<StringRef> genreTable;
    std::unordered_map<std::string, std::uint16_t> genreLookup;
    std::vector<std::uint16_t> trackGenres;
    std::vector<StringRef> mediaTable;
    std::unordered_map<std::string, std::uint16_t> mediaLookup;
    std::vector<std::uint16_t> trackMedia;
    std::vector<PackedPathSlot> pathIndex;
    std::vector<PackedRecordingSlot> recIndex;
    std::vector<PackedBrowseArtist> browseArtists;
    std::vector<std::uint32_t> browseArtistAlbums;
    std::vector<PackedBrowseAlbum> browseAlbums;
    std::vector<PackedBrowseSource> browseSources;
    std::vector<std::uint8_t> blobs;
    std::size_t blobStart = 0;

private:
    std::pair<std::uint32_t, std::uint32_t> appendStringList(const std::vector<std::string> &list)
    {
        if (list.empty()) return {0, 0};
        const std::uint32_t off = static_cast<std::uint32_t>(stringRefs.size());
        for (const std::string &item : list) stringRefs.push_back(strings.intern(item));
        return {off, static_cast<std::uint32_t>(list.size())};
    }

    std::optional<std::uint16_t> internTag(const std::string &value, std::vector<StringRef> &table,
                                           std::unordered_map<std::string, std::uint16_t> &lookup)
    {
        if (value.empty()) return std::nullopt;
        if (const auto it = lookup.find(value); it != lookup.end()) return it->second;
        if (table.size() >= std::numeric_limits<std::uint16_t>::max()) return std::nullopt;
        const auto id = static_cast<std::uint16_t>(table.size());
        table.push_back(strings.intern(value));
        lookup.emplace(value, id);
        return id;
    }

    std::optional<std::int32_t> heldFolder(std::int32_t parent, std::string_view comp) const
    {
        if (parent >= static_cast<std::int32_t>(heldFolders)) return std::nullopt;
        for (std::size_t i = parent < 0 ? 0 : static_cast<std::size_t>(parent) + 1; i < heldFolders; ++i) {
            const auto &node = folders[i];
            if (node.parent == parent && node.compLen == comp.size()
                && m_base->string(node.compOff, node.compLen) == comp) return static_cast<std::int32_t>(i);
        }
        return std::nullopt;
    }

    void indexPathUtf8(std::string_view normPathUtf8)
    {
        const std::size_t total = normPathUtf8.size();
        for (std::size_t segStart = 0; segStart <= total;) {
            std::size_t segEnd = normPathUtf8.find('\x1F', segStart);
            if (segEnd == std::string_view::npos) segEnd = total;
            std::int32_t parent = -1;
            std::size_t compStart = segStart;
            std::size_t slash = normPathUtf8.find('/', compStart);
            while (slash != std::string_view::npos && slash < segEnd) {
                if (slash > compStart) {
                    const std::string_view comp = normPathUtf8.substr(compStart, slash - compStart);
                    const StringRef compRef = strings.intern(comp);
                    const FolderKey key{parent, compRef};
                    const auto it = folderIds.find(key);
                    if (it != folderIds.end()) {
                        parent = it->second;
                    } else if (const auto held = heldFolder(parent, comp)) {
                        folderIds.emplace(key, *held);
                        parent = *held;
                    } else {
                        const auto id = static_cast<std::int32_t>(folders.size());
                        folders.push_back({parent, compRef.off, compRef.len, 0, maskFromUtf8(comp)});
                        folderIds.emplace(key, id);
                        parent = id;
                    }
                }
                compStart = slash + 1;
                slash = normPathUtf8.find('/', compStart);
            }
            const std::string_view fname = normPathUtf8.substr(compStart, segEnd - compStart);
            pathSegments.push_back({
                parent,
                static_cast<std::uint32_t>(compStart),
                static_cast<std::uint32_t>(segEnd),
                0,
                maskFromUtf8(fname),
            });
            if (segEnd == total) break;
            segStart = segEnd + 1;
        }
        pathOffsets.push_back(static_cast<std::uint32_t>(pathSegments.size()));
    }

    std::size_t heldFolders = 0;
    const CatalogueSnapshot *m_base = nullptr;
};

void CataloguePacker::addTrack(const CatalogueBuildTrack &src)
{
    const Search::SearchRecord &rec = src.record;
    PackedTrack pt;
    pt.path = strings.intern(rec.path);
    pt.filename = strings.intern(rec.filename);
    pt.title = strings.intern(rec.title);
    pt.artistName = strings.intern(rec.artistName);
    pt.albumArtistName = strings.intern(rec.albumArtistName);
    pt.albumTitle = strings.intern(rec.albumTitle);
    pt.date = strings.intern(rec.date);
    pt.originalDate = strings.intern(src.originalDate);
    pt.fileTitle = strings.intern(src.fileTitle);
    pt.fileAlbumArtist = strings.intern(src.fileAlbumArtist);
    pt.fileAlbumTitle = strings.intern(src.fileAlbumTitle);
    pt.fileDate = strings.intern(src.fileDate);
    pt.fileOriginalDate = strings.intern(src.fileOriginalDate);
    pt.codec = strings.intern(rec.codec);
    const std::string ext = lowercaseExtension(strings.view(pt.filename), strings.view(pt.path));
    pt.extension = strings.intern(ext);

    pt.normTitle = strings.intern(rec.normTitle);
    pt.normArtist = strings.intern(rec.normArtist);
    pt.normAlbumArtist = strings.intern(rec.normAlbumArtist);
    pt.normAlbum = strings.intern(rec.normAlbum);
    pt.normFilename = strings.intern(rec.normFilename);
    pt.normPath = strings.intern(rec.normPath);

    pt.mbRecordingId = strings.intern(src.mbRecordingId);
    pt.mbReleaseGroupId = strings.intern(src.mbReleaseGroupId);

    pt.durationMs = rec.durationMs;
    pt.fileSize = rec.fileSize;
    pt.fileMtime = rec.fileMtime;
    pt.trackNumber = rec.trackNumber;
    pt.discNumber = rec.discNumber;
    pt.fileTrackNumber = src.fileTrackNumber;
    pt.fileDiscNumber = src.fileDiscNumber;
    pt.sampleRateHz = rec.sampleRateHz;
    pt.bitrateKbps = rec.bitrateKbps;
    pt.channels = rec.channels;
    pt.bitDepth = rec.bitDepth;
    pt.fileRating = src.fileRating;
    pt.effectiveRating = rec.rating0To100;
    pt.year = parseFourDigitYear(strings.view(pt.date));
    const std::string_view radioDate = !pt.fileOriginalDate.empty()
        ? strings.view(pt.fileOriginalDate)
        : (!pt.fileDate.empty()
            ? strings.view(pt.fileDate)
            : (!pt.originalDate.empty() ? strings.view(pt.originalDate) : strings.view(pt.date)));
    pt.radioYear = parseFourDigitYear(radioDate);

    std::uint32_t flags = 0;
    if (rec.source == Search::TrackSource::Mpd) flags |= TrackFlagMpd;
    if (src.hasUserRating) flags |= TrackFlagHasUserRating;
    if (src.hasRadioSummary) flags |= TrackFlagHasRadioSummary;
    if (src.neverRadio) flags |= TrackFlagNeverRadio;
    if (src.noLearn) flags |= TrackFlagNoLearn;
    if (src.contentPin) flags |= TrackFlagContentPin;
    if (src.supportedAudio) flags |= TrackFlagSupportedAudio;
    if (src.bridged) flags |= TrackFlagBridged;
    if (src.pending) flags |= TrackFlagPending;
    if (src.hasScanError) flags |= TrackFlagHasScanError;
    if (src.multiMembership) flags |= TrackFlagMultiMembership;
    if (src.observedNeverRadio) flags |= TrackFlagObservedNeverRadio;
    if (src.observedNoLearn) flags |= TrackFlagObservedNoLearn;

    if (rec.localFile) {
        flags |= TrackFlagHasLocalFile;
        if (rec.localFile->adHoc) flags |= TrackFlagAdHoc;
        pt.fileId = strings.intern(rec.localFile->id);
        pt.placementVersion = rec.localFile->placementVersion;
        const auto &obs = rec.localFile->observed;
        pt.obsSize = obs.signature.size;
        pt.obsMtime = obs.signature.mtimeSeconds;
        if (obs.signature.mtimeNanoseconds) {
            flags |= TrackFlagHasMtimeNsec;
            pt.mtimeNsec = *obs.signature.mtimeNanoseconds;
        }
        pt.device = obs.device;
        pt.inode = obs.inode;
        pt.ctimeSec = obs.ctimeSeconds;
        pt.ctimeNsec = obs.ctimeNanoseconds;
        if (obs.device != 0) flags |= TrackFlagHasDevice;
        if (obs.inode != 0) flags |= TrackFlagHasInode;
        if (obs.ctimeSeconds != 0 || obs.ctimeNanoseconds != 0) flags |= TrackFlagHasCtime;
    }

    if (rec.localCatalogue) {
        flags |= TrackFlagHasLocalCatalogue;
        const auto &lc = *rec.localCatalogue;
        pt.artistKey = strings.intern(lc.artistKey);
        pt.albumKey = strings.intern(lc.albumKey);
        pt.release = strings.intern(lc.release);
        pt.slot = strings.intern(lc.slot);
        pt.recording = strings.intern(lc.recording);
        pt.canonicalRecording = strings.intern(lc.canonicalRecording);
        pt.observedRecording = strings.intern(lc.observedRecording);
        std::tie(pt.albumArtistsOff, pt.albumArtistsLen) = appendStringList(lc.albumArtists);
        std::tie(pt.sourceLinksOff, pt.sourceLinksLen) = appendStringList(lc.sourceLinks);
        std::tie(pt.playLinksOff, pt.playLinksLen) = appendStringList(lc.playLinks);
    }
    pt.flags = flags;

    if (!src.foldedGenres.empty()) {
        pt.genresOff = static_cast<std::uint32_t>(trackGenres.size());
        std::uint32_t count = 0;
        for (const std::string &g : src.foldedGenres) {
            if (const auto id = internTag(g, genreTable, genreLookup)) {
                trackGenres.push_back(*id);
                ++count;
            }
        }
        pt.genresLen = count;
    }
    if (!src.mediaTags.empty()) {
        pt.mediaOff = static_cast<std::uint32_t>(trackMedia.size());
        std::uint32_t count = 0;
        for (const std::string &m : src.mediaTags) {
            if (const auto id = internTag(m, mediaTable, mediaLookup)) {
                trackMedia.push_back(*id);
                ++count;
            }
        }
        pt.mediaLen = count;
    }

    const auto trackIdx = static_cast<std::uint32_t>(tracks.size());
    pathIndex.push_back({xxh64(strings.view(pt.path)), trackIdx, 0});

    // Index all distinct non-empty recording IDs for O(log N) lookup by any alias.
    std::array<StringRef, 3> recRefs = {pt.recording, pt.canonicalRecording, pt.observedRecording};
    for (std::size_t r = 0; r < recRefs.size(); ++r) {
        if (recRefs[r].empty()) continue;
        bool dup = false;
        for (std::size_t prev = 0; prev < r; ++prev) {
            if (recRefs[prev].off == recRefs[r].off && recRefs[prev].len == recRefs[r].len) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            recIndex.push_back({xxh64(strings.view(recRefs[r])), recRefs[r], trackIdx, 0});
        }
    }

    PackedNormMasks pm;
    pm.masks = Search::recordNormMasks(rec);
    normMasks.push_back(pm);
    indexPathUtf8(pt.normPath.empty() ? std::string_view{} : std::string_view(rec.normPath));
    tracks.push_back(pt);
}

void CataloguePacker::addAlbum(const CatalogueBuildBrowseAlbum &srcAlb)
{
    PackedBrowseAlbum dst;
    dst.key = strings.intern(srcAlb.key);
    dst.browseId = strings.intern(srcAlb.display.browseId);
    dst.artistKey = strings.intern(srcAlb.artistKey);
    dst.title = strings.intern(srcAlb.display.title);
    dst.albumArtistName = strings.intern(srcAlb.display.albumArtistName);
    dst.date = strings.intern(srcAlb.display.date);
    dst.originalDate = strings.intern(srcAlb.display.originalDate);
    dst.representativeDir = strings.intern(srcAlb.display.representativeDir);
    dst.browseDetail = strings.intern(srcAlb.display.browseDetail);
    dst.addedMtime = srcAlb.display.addedMtime;
    dst.trackCount = srcAlb.display.trackCount;
    std::tie(dst.commonArtistsOff, dst.commonArtistsLen) = appendStringList(srcAlb.commonAlbumArtists);
    dst.sourcesOff = static_cast<std::uint32_t>(browseSources.size());
    dst.sourcesLen = static_cast<std::uint32_t>(srcAlb.sources.size());
    for (const auto &srcFile : srcAlb.sources) {
        PackedBrowseSource pbs;
        pbs.path = strings.intern(srcFile.path);
        pbs.fileId = strings.intern(srcFile.fileId);
        pbs.slot = strings.intern(srcFile.slot);
        pbs.title = strings.intern(srcFile.title);
        if (!srcFile.evidence.empty()) {
            const std::size_t off = blobStart + blobs.size();
            const std::size_t len = srcFile.evidence.size();
            if (off <= std::numeric_limits<std::uint32_t>::max()
                && len <= std::numeric_limits<std::uint32_t>::max() - off) {
                blobs.insert(blobs.end(), srcFile.evidence.begin(), srcFile.evidence.end());
                pbs.evidence = {static_cast<std::uint32_t>(off), static_cast<std::uint32_t>(len)};
            }
        }
        pbs.version = srcFile.version;
        pbs.medium = srcFile.medium;
        pbs.position = srcFile.position;
        browseSources.push_back(pbs);
    }
    browseAlbums.push_back(dst);
}

void CataloguePacker::sortIndexes()
{
    std::sort(pathIndex.begin(), pathIndex.end(), [&](const PackedPathSlot &a, const PackedPathSlot &b) {
        if (a.hash != b.hash) return a.hash < b.hash;
        const std::string_view sa = strings.view(tracks[a.trackIndex].path);
        const std::string_view sb = strings.view(tracks[b.trackIndex].path);
        if (sa != sb) return sa < sb;
        return a.trackIndex < b.trackIndex;
    });

    std::sort(recIndex.begin(), recIndex.end(), [&](const PackedRecordingSlot &a, const PackedRecordingSlot &b) {
        if (a.hash != b.hash) return a.hash < b.hash;
        const std::string_view sa = strings.view(a.key);
        const std::string_view sb = strings.view(b.key);
        if (sa != sb) return sa < sb;
        return a.trackIndex < b.trackIndex;
    });
}

// The patched rows and the arrays rebuilt around them.
struct CatalogueSnapshot::Patch {
    std::string stamp;
    std::vector<char> strings;
    std::vector<std::uint8_t> blobs;
    std::vector<StringRef> stringRefs;
    std::vector<PackedTrack> tracks;
    std::vector<PackedNormMasks> normMasks;
    std::vector<PackedFolderNode> folders;
    std::vector<PackedPathSegment> pathSegments;
    std::vector<std::uint32_t> pathOffsets;
    std::vector<StringRef> genreTable;
    std::vector<std::uint16_t> trackGenres;
    std::vector<StringRef> mediaTable;
    std::vector<std::uint16_t> trackMedia;
    std::vector<PackedPathSlot> pathIndex;
    std::vector<PackedRecordingSlot> recordingIndex;
    std::vector<PackedBrowseArtist> browseArtists;
    std::vector<std::uint32_t> browseArtistAlbums;
    std::vector<PackedBrowseAlbum> browseAlbums;
    std::vector<PackedBrowseSource> browseSources;
};

namespace {

constexpr std::uint32_t kDropped = std::numeric_limits<std::uint32_t>::max();

// The rows of an ordered array after some are removed and others inserted, as
// runs of the old array and of the inserted rows.
struct RowPlan {
    struct Run {
        bool added = false;
        std::size_t begin = 0, end = 0;
    };
    std::vector<Run> runs;
    std::vector<std::uint32_t> oldRow; // new position of each old row, or kDropped
    std::vector<std::uint32_t> newRow; // new position of each inserted row
    std::size_t size = 0;

    // Both lists ascend. A row inserted at `i` goes before old row `i`.
    RowPlan(std::size_t count, const std::vector<std::uint32_t> &removed, const std::vector<std::uint32_t> &inserted)
        : oldRow(count, kDropped)
        , newRow(inserted.size())
    {
        std::size_t at = 0, drop = 0, add = 0;
        const auto run = [&](bool added, std::size_t begin, std::size_t end) {
            if (begin == end) return;
            auto &positions = added ? newRow : oldRow;
            for (std::size_t i = begin; i < end; ++i) positions[i] = static_cast<std::uint32_t>(size++);
            runs.push_back({added, begin, end});
        };
        for (;;) {
            std::size_t next = count;
            if (drop < removed.size()) next = std::min<std::size_t>(next, removed[drop]);
            if (add < inserted.size()) next = std::min<std::size_t>(next, inserted[add]);
            run(false, at, next);
            at = next;
            const auto first = add;
            while (add < inserted.size() && inserted[add] == at) ++add;
            run(true, first, add);
            if (drop < removed.size() && removed[drop] == at) {
                ++drop;
                ++at;
            } else if (at == count) {
                return;
            }
        }
    }

    template<class T>
    std::vector<T> apply(std::span<const T> old, const std::vector<T> &added) const
    {
        std::vector<T> out;
        out.reserve(size);
        for (const auto &run : runs) {
            const T *from = run.added ? added.data() : old.data();
            out.insert(out.end(), from + run.begin, from + run.end);
        }
        return out;
    }

    // Slots stay in order because the plan keeps the order of old rows.
    template<class Slot, class Before>
    std::vector<Slot> applyIndex(std::span<const Slot> old, std::vector<Slot> added, Before before) const
    {
        for (auto &slot : added) slot.trackIndex = newRow[slot.trackIndex];
        std::sort(added.begin(), added.end(), before);
        std::vector<Slot> out;
        out.reserve(old.size() + added.size());
        auto next = added.cbegin();
        for (Slot slot : old) {
            slot.trackIndex = slot.trackIndex < oldRow.size() ? oldRow[slot.trackIndex] : kDropped;
            if (slot.trackIndex == kDropped) continue;
            while (next != added.cend() && before(*next, slot)) out.push_back(*next++);
            out.push_back(slot);
        }
        out.insert(out.end(), next, added.cend());
        return out;
    }
};

} // namespace

std::shared_ptr<const CatalogueSnapshot> CataloguePacker::patch(const std::shared_ptr<const CatalogueSnapshot> &base,
                                                                const CataloguePatch &change)
{
    const auto &held = *base;
    auto owned = std::make_shared<CatalogueSnapshot::Patch>();
    owned->stamp = change.stamp;
    const auto albumBefore = [&](const PackedBrowseAlbum &album, std::string_view key) { return held.string(album.key) < key; };

    // A mapped file is not checked in full when it opens.
    const auto rangeIn = [](const auto &rows, std::uint32_t off, std::uint32_t len) {
        using Span = std::decay_t<decltype(rows)>;
        return validRange(off, len, rows.size()) && len > 0 ? rows.subspan(off, len) : Span{};
    };

    // Albums. Their files name the rows to replace.
    std::vector<std::uint32_t> removedAlbums, albumPlaces;
    for (const auto &key : change.removedAlbums)
        if (const auto index = held.findBrowseAlbum(key)) removedAlbums.push_back(*index);
    std::ranges::sort(removedAlbums);
    std::unordered_map<std::string_view, std::uint32_t> albumByKey;
    for (const auto &album : change.albums) {
        const auto place = std::lower_bound(held.m_browseAlbums.begin(), held.m_browseAlbums.end(), album.key, albumBefore);
        albumPlaces.push_back(static_cast<std::uint32_t>(place - held.m_browseAlbums.begin()));
        albumByKey.emplace(album.key, static_cast<std::uint32_t>(browseAlbums.size()));
        addAlbum(album);
    }
    const RowPlan albums(held.m_browseAlbums.size(), removedAlbums, albumPlaces);

    std::unordered_set<std::string_view> files(change.files.begin(), change.files.end());
    std::vector<std::uint32_t> removedRows, rowPlaces;
    for (const auto index : removedAlbums) {
        const auto &album = held.m_browseAlbums[index];
        for (const auto &source : rangeIn(held.m_browseSources, album.sourcesOff, album.sourcesLen))
            held.forEachTrackByPath(held.string(source.path), [&](std::uint32_t row) {
                const auto &track = held.m_tracks[row];
                if (!(track.flags & TrackFlagMpd) && files.contains(held.string(track.fileId))) removedRows.push_back(row);
            });
    }
    std::ranges::sort(removedRows);
    const auto repeated = std::ranges::unique(removedRows);
    removedRows.erase(repeated.begin(), repeated.end());

    const auto local = std::partition_point(held.m_tracks.begin(), held.m_tracks.end(),
        [](const PackedTrack &track) { return !(track.flags & TrackFlagMpd); });
    for (const auto &row : change.tracks) {
        const auto &rec = row.record;
        const std::tuple<std::string_view, std::string_view, std::string_view> key(rec.path,
            rec.localFile ? std::string_view(rec.localFile->id) : std::string_view{},
            rec.localCatalogue ? std::string_view(rec.localCatalogue->albumKey) : std::string_view{});
        const auto place = std::lower_bound(held.m_tracks.begin(), local, key, [&](const PackedTrack &track, const auto &wanted) {
            return std::tuple(held.string(track.path), held.string(track.fileId), held.string(track.albumKey)) < wanted;
        });
        rowPlaces.push_back(static_cast<std::uint32_t>(place - held.m_tracks.begin()));
        addTrack(row);
    }
    const RowPlan rows(held.m_tracks.size(), removedRows, rowPlaces);
    owned->tracks = rows.apply(held.m_tracks, tracks);
    owned->normMasks = rows.apply(held.m_normMasks, normMasks);
    owned->pathOffsets.reserve(rows.size + 1);
    owned->pathOffsets.push_back(0);
    owned->pathSegments.reserve(held.m_pathSegments.size() + pathSegments.size());
    for (const auto &run : rows.runs) {
        const std::span<const std::uint32_t> offsets = run.added ? std::span<const std::uint32_t>(pathOffsets) : held.m_pathOffsets;
        const auto *segments = run.added ? pathSegments.data() : held.m_pathSegments.data();
        const auto shift = static_cast<std::uint32_t>(owned->pathSegments.size()) - offsets[run.begin];
        owned->pathSegments.insert(owned->pathSegments.end(), segments + offsets[run.begin], segments + offsets[run.end]);
        for (std::size_t i = run.begin; i < run.end; ++i) owned->pathOffsets.push_back(offsets[i + 1] + shift);
    }
    const auto text = [&](StringRef ref) {
        const auto added = strings.view(ref);
        return added.empty() ? held.string(ref) : added;
    };
    owned->pathIndex = rows.applyIndex(held.m_pathIndex, std::move(pathIndex),
        [&](const PackedPathSlot &a, const PackedPathSlot &b) {
            if (a.hash != b.hash) return a.hash < b.hash;
            const auto pathA = text(owned->tracks[a.trackIndex].path), pathB = text(owned->tracks[b.trackIndex].path);
            return pathA != pathB ? pathA < pathB : a.trackIndex < b.trackIndex;
        });
    owned->recordingIndex = rows.applyIndex(held.m_recordingIndex, std::move(recIndex),
        [&](const PackedRecordingSlot &a, const PackedRecordingSlot &b) {
            if (a.hash != b.hash) return a.hash < b.hash;
            const auto keyA = text(a.key), keyB = text(b.key);
            return keyA != keyB ? keyA < keyB : a.trackIndex < b.trackIndex;
        });

    owned->browseAlbums = albums.apply(held.m_browseAlbums, browseAlbums);
    owned->browseSources.reserve(held.m_browseSources.size() + browseSources.size());
    {
        std::size_t next = 0;
        for (const auto &run : albums.runs) {
            const std::span<const PackedBrowseSource> from = run.added
                ? std::span<const PackedBrowseSource>(browseSources) : held.m_browseSources;
            for (std::size_t i = run.begin; i < run.end; ++i, ++next) {
                auto &album = owned->browseAlbums[next];
                const auto sources = rangeIn(from, album.sourcesOff, album.sourcesLen);
                album.sourcesOff = static_cast<std::uint32_t>(owned->browseSources.size());
                album.sourcesLen = static_cast<std::uint32_t>(sources.size());
                owned->browseSources.insert(owned->browseSources.end(), sources.begin(), sources.end());
            }
        }
    }

    // Artists.
    std::vector<std::uint32_t> removedArtists, artistPlaces;
    std::vector<std::vector<std::uint32_t>> artistAlbums;
    const auto keptAlbums = [&](const PackedBrowseArtist &artist, std::vector<std::uint32_t> &out) {
        for (const auto album : rangeIn(held.m_browseArtistAlbums, artist.albumsOff, artist.albumsLen))
            if (album < albums.oldRow.size() && albums.oldRow[album] != kDropped) out.push_back(albums.oldRow[album]);
    };
    for (const auto &artist : change.artists) {
        const auto place = std::lower_bound(held.m_browseArtists.begin(), held.m_browseArtists.end(), artist.key,
            [&](const PackedBrowseArtist &a, std::string_view key) { return held.string(a.key) < key; });
        const auto at = static_cast<std::uint32_t>(place - held.m_browseArtists.begin());
        std::vector<std::uint32_t> list;
        if (place != held.m_browseArtists.end() && held.string(place->key) == artist.key) {
            removedArtists.push_back(at);
            keptAlbums(*place, list);
        }
        for (const auto &key : artist.albumKeys)
            if (const auto found = albumByKey.find(key); found != albumByKey.end()) list.push_back(albums.newRow[found->second]);
        if (list.empty()) continue;
        std::ranges::sort(list);
        PackedBrowseArtist dst;
        dst.key = strings.intern(artist.key);
        dst.browseId = strings.intern(artist.display.browseId);
        dst.name = strings.intern(artist.display.name);
        dst.browseDetail = strings.intern(artist.display.browseDetail);
        dst.albumCount = static_cast<std::int32_t>(list.size());
        browseArtists.push_back(dst);
        artistPlaces.push_back(at);
        artistAlbums.push_back(std::move(list));
    }
    const RowPlan artists(held.m_browseArtists.size(), removedArtists, artistPlaces);
    owned->browseArtists = artists.apply(held.m_browseArtists, browseArtists);
    {
        std::size_t next = 0;
        auto &lists = owned->browseArtistAlbums;
        lists.reserve(held.m_browseArtistAlbums.size() + 16);
        for (const auto &run : artists.runs) {
            for (std::size_t i = run.begin; i < run.end; ++i, ++next) {
                auto &artist = owned->browseArtists[next];
                const auto start = lists.size();
                if (run.added) lists.insert(lists.end(), artistAlbums[i].begin(), artistAlbums[i].end());
                else keptAlbums(artist, lists);
                artist.albumsOff = static_cast<std::uint32_t>(start);
                artist.albumsLen = static_cast<std::uint32_t>(lists.size() - start);
            }
        }
    }

    const auto poolEnd = [](std::size_t size) { return size > std::numeric_limits<std::uint32_t>::max(); };
    if (strings.overflowed() || poolEnd(blobStart + blobs.size())) return nullptr;
    const auto extend = [](const auto &old, const auto &added, auto &out) {
        out.reserve(old.size() + added.size());
        out.insert(out.end(), old.begin(), old.end());
        out.insert(out.end(), added.begin(), added.end());
    };
    extend(held.m_moreStrings, strings.bytes(), owned->strings);
    extend(held.m_moreBlobs, blobs, owned->blobs);
    owned->stringRefs = std::move(stringRefs);
    owned->folders = std::move(folders);
    owned->genreTable = std::move(genreTable);
    owned->trackGenres = std::move(trackGenres);
    owned->mediaTable = std::move(mediaTable);
    owned->trackMedia = std::move(trackMedia);

    std::shared_ptr<CatalogueSnapshot> out(new CatalogueSnapshot());
    out->m_snapshot = held.m_snapshot;
    out->m_stamp = owned->stamp;
    out->m_meta = held.m_meta;
    out->m_meta.catalogueRevision = change.catalogueRevision;
    out->m_strings = held.m_strings;
    out->m_moreStrings = owned->strings;
    out->m_blobs = held.m_blobs;
    out->m_moreBlobs = owned->blobs;
    out->m_stringRefs = owned->stringRefs;
    out->m_tracks = owned->tracks;
    out->m_normMasks = owned->normMasks;
    out->m_folders = owned->folders;
    out->m_pathSegments = owned->pathSegments;
    out->m_pathOffsets = owned->pathOffsets;
    out->m_genreTable = owned->genreTable;
    out->m_trackGenres = owned->trackGenres;
    out->m_mediaTable = owned->mediaTable;
    out->m_trackMedia = owned->trackMedia;
    out->m_pathIndex = owned->pathIndex;
    out->m_recordingIndex = owned->recordingIndex;
    out->m_browseArtists = owned->browseArtists;
    out->m_browseArtistAlbums = owned->browseArtistAlbums;
    out->m_browseAlbums = owned->browseAlbums;
    out->m_browseSources = owned->browseSources;
    out->m_patch = std::move(owned);
    return out;
}

std::shared_ptr<const CatalogueSnapshot> CatalogueSnapshot::patched(const std::shared_ptr<const CatalogueSnapshot> &base,
                                                                    const CataloguePatch &patch)
{
    return base ? CataloguePacker(base.get()).patch(base, patch) : nullptr;
}

// ---- writeCatalogueProjection ----------------------------------------------

bool localRowBefore(const CatalogueBuildTrack &a, const CatalogueBuildTrack &b)
{
    const auto key = [](const CatalogueBuildTrack &row) {
        const auto &rec = row.record;
        return std::tuple<std::string_view, std::string_view, std::string_view>(rec.path,
            rec.localFile ? std::string_view(rec.localFile->id) : std::string_view{},
            rec.localCatalogue ? std::string_view(rec.localCatalogue->albumKey) : std::string_view{});
    };
    return key(a) < key(b);
}

bool writeCatalogueProjection(const std::string &destPath,
                              std::string_view stamp,
                              const CatalogueBuildInput &input,
                              const std::function<bool()> &cancelled,
                              std::string *errorOut)
{
    if (cancelled && cancelled()) return false;
    if (input.tracks.size() > std::numeric_limits<std::uint32_t>::max()) {
        if (errorOut) *errorOut = "Track count exceeds uint32 range";
        return false;
    }

    CataloguePacker pack;
    const std::size_t n = input.tracks.size();
    pack.tracks.reserve(n);
    pack.normMasks.reserve(n);
    pack.pathSegments.reserve(n);
    pack.pathOffsets.reserve(n + 1);
    pack.pathIndex.reserve(n);
    pack.recIndex.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        if ((i & 4095) == 0 && cancelled && cancelled()) return false;
        pack.addTrack(input.tracks[i]);
    }
    if (cancelled && cancelled()) return false;
    pack.sortIndexes();

    if (input.hasBrowseSection) {
        std::vector<std::size_t> albumOrder(input.browseAlbums.size());
        for (std::size_t i = 0; i < albumOrder.size(); ++i) albumOrder[i] = i;
        std::sort(albumOrder.begin(), albumOrder.end(), [&](std::size_t a, std::size_t b) {
            return input.browseAlbums[a].key < input.browseAlbums[b].key;
        });

        pack.browseAlbums.reserve(albumOrder.size());
        std::unordered_map<std::string_view, std::uint32_t> albumIndexByKey;
        albumIndexByKey.reserve(albumOrder.size());

        for (const std::size_t ord : albumOrder) {
            if (cancelled && cancelled()) return false;
            const auto &srcAlb = input.browseAlbums[ord];
            const auto albumIdx = static_cast<std::uint32_t>(pack.browseAlbums.size());
            pack.addAlbum(srcAlb);
            albumIndexByKey.emplace(srcAlb.key, albumIdx);
        }

        std::vector<std::size_t> artistOrder(input.browseArtists.size());
        for (std::size_t i = 0; i < artistOrder.size(); ++i) artistOrder[i] = i;
        std::sort(artistOrder.begin(), artistOrder.end(), [&](std::size_t a, std::size_t b) {
            return input.browseArtists[a].key < input.browseArtists[b].key;
        });

        pack.browseArtists.reserve(artistOrder.size());
        for (const std::size_t ord : artistOrder) {
            if (cancelled && cancelled()) return false;
            const auto &srcArt = input.browseArtists[ord];
            PackedBrowseArtist dst;
            dst.key = pack.strings.intern(srcArt.key);
            dst.browseId = pack.strings.intern(srcArt.display.browseId);
            dst.name = pack.strings.intern(srcArt.display.name);
            dst.browseDetail = pack.strings.intern(srcArt.display.browseDetail);
            dst.albumCount = srcArt.display.albumCount;
            dst.albumsOff = static_cast<std::uint32_t>(pack.browseArtistAlbums.size());
            std::uint32_t count = 0;
            for (const std::string &albumKey : srcArt.albumKeys) {
                const auto it = albumIndexByKey.find(albumKey);
                if (it != albumIndexByKey.end()) {
                    pack.browseArtistAlbums.push_back(it->second);
                    ++count;
                }
            }
            dst.albumsLen = count;
            pack.browseArtists.push_back(dst);
        }
    }

    PackedCatalogueMeta meta{};
    meta.searchCacheFormatVersion = input.searchCacheFormatVersion;
    meta.foldVersion = input.foldVersion;
    meta.schemaVersion = input.schemaVersion;
    meta.hasBrowseSection = input.hasBrowseSection ? 1u : 0u;
    meta.catalogueRevision = input.catalogueRevision;
    meta.coreGeneration = pack.strings.intern(input.coreGeneration);
    meta.coreWriterOrigin = pack.strings.intern(input.coreWriterOrigin);
    meta.coreScopeDigest = pack.strings.intern(input.coreScopeDigest);
    meta.mpdRevision = pack.strings.intern(input.mpdRevision);

    if (pack.strings.overflowed()) {
        if (errorOut) *errorOut = "Catalogue string pool exceeded 4 GiB limit";
        return false;
    }
    if (cancelled && cancelled()) return false;

    const std::array<PackedCatalogueMeta, 1> metaArr = {meta};
    const std::array<SectionSpec, 19> sections = {{
        {CatSecMeta, 8, std::as_bytes(std::span(metaArr))},
        {CatSecStrings, 8, asBytes(pack.strings.bytes())},
        {CatSecStringRefs, 8, asBytes(pack.stringRefs)},
        {CatSecTracks, 8, asBytes(pack.tracks)},
        {CatSecNormMasks, 8, asBytes(pack.normMasks)},
        {CatSecFolderNodes, 8, asBytes(pack.folders)},
        {CatSecPathSegments, 8, asBytes(pack.pathSegments)},
        {CatSecPathOffsets, 8, asBytes(pack.pathOffsets)},
        {CatSecGenreTable, 8, asBytes(pack.genreTable)},
        {CatSecTrackGenres, 8, asBytes(pack.trackGenres)},
        {CatSecMediaTable, 8, asBytes(pack.mediaTable)},
        {CatSecTrackMedia, 8, asBytes(pack.trackMedia)},
        {CatSecPathIndex, 8, asBytes(pack.pathIndex)},
        {CatSecRecordingIndex, 8, asBytes(pack.recIndex)},
        {CatSecBrowseArtists, 8, asBytes(pack.browseArtists)},
        {CatSecBrowseArtistAlbums, 8, asBytes(pack.browseArtistAlbums)},
        {CatSecBrowseAlbums, 8, asBytes(pack.browseAlbums)},
        {CatSecBrowseSources, 8, asBytes(pack.browseSources)},
        {CatSecBlobPool, 8, asBytes(pack.blobs)},
    }};
    return writeMappedProjection(destPath, kCatalogueMagic, kCatalogueFormatVersion, stamp, sections, errorOut);
}

} // namespace muzaiten::projections
