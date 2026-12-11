#pragma once

#include "extensions/ServiceRouting.h"

// Artwork and provider keys follow the extension that supplied them.
inline void applyPublicListingRoute(Track &track, const ServiceRouteResult &route)
{
    if (route.uri.isEmpty() || route.uri == track.path) return;
    const auto previous = MediaRef::fromUri(track.path);
    track.path = route.uri;
    if (previous && previous->extensionId != route.extensionId) {
        track.extensionAlbumKey.clear();
        track.extensionArtistKey.clear();
        track.extensionEntities.reset();
        track.extensionArtworkRef.clear();
        track.extensionArtworkSha256.clear();
        track.extensionArtworkWidth = 0;
        track.extensionArtworkHeight = 0;
    }
}
