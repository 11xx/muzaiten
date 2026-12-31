#pragma once

namespace muzaiten::domain {

inline constexpr auto legacyAlbumRatingKind = "org.muzaiten.legacy-album-rating/1";
inline constexpr auto legacyPlaycountKind = "org.muzaiten.legacy-playcount-baseline/1";
inline constexpr auto legacyPlaylistMatchKind = "org.muzaiten.legacy-playlist-match/1";
inline constexpr auto legacyLibraryRowKind = "org.muzaiten.library-row/1";
inline constexpr auto legacyAdoptionName = ".legacy-adoption.json";
inline constexpr auto legacyRollbackName = ".legacy-rollback.cbor";
inline constexpr auto legacySettledName = ".legacy-settled.json";
inline constexpr auto legacyScrobbleSettingsName = ".legacy-scrobble-settings.cache";
inline constexpr auto legacySuccessorName = ".legacy-successor.json";
inline constexpr auto legacySelectionStageName = "bridge-publication";

} // namespace muzaiten::domain
