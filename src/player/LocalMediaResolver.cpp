#include "player/LocalMediaResolver.h"

#include "core/MediaRef.h"
#include "native/Fs.h"

#include <utility>

LocalMediaResolver::LocalMediaResolver(PathResolver resolver)
    : m_resolver(std::move(resolver))
{
}

Async::RequestId LocalMediaResolver::resolve(const Track &track, ResolvePurpose, Done done)
{
    Async::Result<PlayableSource> result;
    result.request = ++m_nextRequest;
    const std::string path = track.hasServiceSource() ? std::string() : m_resolver ? m_resolver(track) : track.path;
    if (!path.empty()) {
        result.status = Async::Status::Ok;
        PlayableSource source;
        source.url = muzaiten::native::fileUrlFromLocalPath(path);
        source.local = true;
        result.value = std::move(source);
    } else {
        result.error = {"unresolvable", "The local track has no readable path"};
    }
    const Async::RequestId request = result.request;
    done(std::move(result));
    return request;
}

void LocalMediaResolver::cancel(Async::RequestId) {}
