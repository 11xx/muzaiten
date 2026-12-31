#pragma once

#include "projections/CatalogueCompiler.h"
#include "projections/CatalogueSnapshot.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

namespace catalogue_contents {

using namespace muzaiten::projections;

// Every value that a reader can get from a snapshot, without array positions
// that depend on the order in which text was added.
inline std::vector<std::string> contents(const CatalogueSnapshot &snapshot)
{
    std::vector<std::string> out;
    const auto &meta = snapshot.meta();
    out.push_back(std::format("meta {} {} {} {} {} {} {} {}", snapshot.stamp(), meta.catalogueRevision, meta.hasBrowseSection,
        snapshot.coreGeneration(), snapshot.coreWriterOrigin(), snapshot.coreScopeDigest(), snapshot.mpdRevision(), snapshot.trackCount()));
    const auto list = [&](std::uint32_t off, std::uint32_t len) {
        std::string joined;
        for (const auto ref : snapshot.stringRefSlice(off, len)) joined += snapshot.str(ref) + ',';
        return joined;
    };
    constexpr std::size_t names = offsetof(PackedTrack, albumArtistsOff) / sizeof(StringRef);
    static_assert(offsetof(PackedTrack, albumArtistsOff) % sizeof(StringRef) == 0);
    const auto tracks = snapshot.tracks();
    for (std::uint32_t i = 0; i < tracks.size(); ++i) {
        const auto &track = tracks[i];
        std::string row = std::format("track {}:", i);
        for (std::size_t n = 0; n < names; ++n) row += snapshot.str(reinterpret_cast<const StringRef *>(&track)[n]) + '|';
        row += list(track.albumArtistsOff, track.albumArtistsLen) + '|' + list(track.sourceLinksOff, track.sourceLinksLen) + '|'
            + list(track.playLinksOff, track.playLinksLen);
        for (const auto &genre : snapshot.trackFoldedGenres(i)) row += "|genre " + genre;
        for (const auto &media : snapshot.trackMediaTags(i)) row += "|media " + media;
        const auto *numbers = reinterpret_cast<const std::uint8_t *>(&track.placementVersion);
        for (const auto *at = numbers; at != reinterpret_cast<const std::uint8_t *>(&track + 1); ++at) row += std::format("{:02x}", *at);
        const auto *masks = reinterpret_cast<const std::uint64_t *>(&snapshot.normMasks()[i]);
        for (std::size_t m = 0; m < sizeof(PackedNormMasks) / 8; ++m) row += std::format(" {:x}", masks[m]);
        for (auto s = snapshot.pathOffsets()[i]; s < snapshot.pathOffsets()[i + 1]; ++s) {
            const auto &segment = snapshot.pathSegments()[s];
            std::string folder;
            for (auto node = segment.leaf; node >= 0; node = snapshot.folderNodes()[static_cast<std::size_t>(node)].parent) {
                const auto &entry = snapshot.folderNodes()[static_cast<std::size_t>(node)];
                folder += std::format("<{}:{:x}", snapshot.string(entry.compOff, entry.compLen), entry.mask);
            }
            row += std::format(" [{} {} {} {:x}]", folder, segment.filenameStart, segment.filenameEnd, segment.filenameMask);
        }
        out.push_back(std::move(row));
        std::string found = std::format("lookup {}:", i);
        snapshot.forEachTrackByPath(snapshot.string(track.path), [&](std::uint32_t hit) { found += std::format(" p{}", hit); });
        for (const auto ref : {track.recording, track.canonicalRecording, track.observedRecording})
            snapshot.forEachTrackByRecording(snapshot.string(ref), [&](std::uint32_t hit) { found += std::format(" r{}", hit); });
        out.push_back(std::move(found));
    }
    for (std::uint32_t i = 0; i < snapshot.browseAlbums().size(); ++i) {
        const auto &packed = snapshot.browseAlbums()[i];
        const auto album = browseAlbumFromSnapshot(snapshot, i);
        const auto &d = album.display;
        std::string row = std::format("album {} {}: {}|{}|{}|{}|{}|{}|{}|{}|{}|{}", i, snapshot.string(packed.key), d.browseId, d.title,
            d.albumArtistName, d.date, d.originalDate, d.representativeDir, d.browseDetail, d.addedMtime, d.trackCount, album.artistKey);
        for (const auto &artist : album.commonAlbumArtists) row += "|by " + artist;
        for (const auto &source : album.sources) {
            row += std::format("\n  {}|{}|{}|{}|{}|{}|{} ", source.path, source.file, source.slot, source.version, source.medium,
                source.position, source.title);
            for (const auto byte : source.evidence) row += std::format("{:02x}", byte);
        }
        if (snapshot.findBrowseAlbum(snapshot.string(packed.key)) != i) row += " not found by key";
        out.push_back(std::move(row));
    }
    for (std::uint32_t i = 0; i < snapshot.browseArtists().size(); ++i) {
        const auto &packed = snapshot.browseArtists()[i];
        const auto artist = snapshot.materializeBrowseArtist(i);
        std::string row = std::format("artist {} {}: {}|{}|{}|{}", i, snapshot.string(packed.key), artist.browseId, artist.name,
            artist.browseDetail, artist.albumCount);
        for (const auto album : snapshot.browseArtistAlbums().subspan(packed.albumsOff, packed.albumsLen)) row += std::format(" {}", album);
        if (snapshot.findBrowseArtist(snapshot.string(packed.key)) != i) row += " not found by key";
        out.push_back(std::move(row));
    }
    return out;
}

inline std::string firstDifference(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    for (std::size_t i = 0; i < std::max(a.size(), b.size()); ++i) {
        const auto left = i < a.size() ? a[i] : std::string("(none)"), right = i < b.size() ? b[i] : std::string("(none)");
        if (left != right) return "\nrefreshed: " + left + "\nrebuilt:   " + right;
    }
    return {};
}

} // namespace catalogue_contents
