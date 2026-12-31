#pragma once

#include "extensions/ServiceRouting.h"

// Artwork, provider keys and the reported like state follow the extension that supplied them.
inline void applyPublicListingRoute(Track &track, const ServiceRouteResult &route)
{
    if (route.uri.empty() || route.uri == track.path) return;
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
        track.extensionArtworkProvisional = false;
        track.extensionArtworkRefDead = false;
        track.extensionArtworkPublicFallback = false;
        track.extensionLikeStatus.clear();
    }
}
