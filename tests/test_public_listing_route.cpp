#include "core/MediaRef.h"
#include "core/Track.h"
#include "extensions/PublicListingRoute.h"
#include "native_test/NativeTest.h"

#include <string>

namespace {

Track suppliedTrack()
{
    Track track;
    track.path = MediaRef{"example.first", "song-1"}.toUri();
    track.title = "Synthetic Song";
    track.extensionLikeStatus = "like";
    track.extensionArtworkRef = "cover-1";
    track.extensionArtworkProvisional = true;
    track.extensionArtworkRefDead = true;
    track.extensionArtworkPublicFallback = true;
    track.extensionAlbumKey = "album-1";
    return track;
}

ServiceRouteResult routeTo(const std::string &extension)
{
    ServiceRouteResult route;
    route.status = ServiceRouteResult::Status::Routed;
    route.extensionId = extension;
    route.uri = MediaRef{extension, "song-1"}.toUri();
    return route;
}

} // namespace

class PublicListingRouteTest final {
public:
    NT_SUITE(PublicListingRouteTest)
    NT_CASE(anotherProviderStartsWithoutTheFirstOnesState)
    NT_CASE(theSameProviderKeepsItsState)
    NT_END_SUITE()

    void anotherProviderStartsWithoutTheFirstOnesState()
    {
        Track track = suppliedTrack();
        applyPublicListingRoute(track, routeTo("example.second"));
        NT_COMPARE(track.path, routeTo("example.second").uri);
        NT_COMPARE(track.title, std::string("Synthetic Song"));
        NT_VERIFY(track.extensionArtworkRef.empty());
        NT_VERIFY2(track.extensionLikeStatus.empty(), "the heart of the first provider is still shown");
        NT_VERIFY(!track.extensionArtworkProvisional);
        NT_VERIFY(!track.extensionArtworkRefDead);
        NT_VERIFY(!track.extensionArtworkPublicFallback);
    }

    void theSameProviderKeepsItsState()
    {
        Track track = suppliedTrack();
        ServiceRouteResult route = routeTo("example.first");
        route.uri = MediaRef{"example.first", "song-2"}.toUri();
        applyPublicListingRoute(track, route);
        NT_COMPARE(track.path, route.uri);
        NT_COMPARE(track.extensionLikeStatus, std::string("like"));
        NT_COMPARE(track.extensionArtworkRef, std::string("cover-1"));
        NT_VERIFY(track.extensionArtworkProvisional);
    }
};

NT_MAIN(PublicListingRouteTest)
