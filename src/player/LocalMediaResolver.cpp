#include "player/LocalMediaResolver.h"
#include "native/Fs.h"
#include "core/MediaRef.h"

#include <utility>

LocalMediaResolver::LocalMediaResolver(PathResolver resolver)
    : m_resolver(std::move(resolver))
{
}

Async::RequestId LocalMediaResolver::resolve(const Track &track, ResolvePurpose, Done done)
{
    Async::Result<PlayableSource> result;
    result.request = ++m_nextRequest;
    const QString path = track.hasServiceSource() ? QString() : m_resolver ? m_resolver(track) : track.path;
    if (!path.isEmpty()) {
        result.status = Async::Status::Ok;
        PlayableSource source;
        source.url = QString::fromStdString(muzaiten::native::fileUrlFromLocalPath(path.toStdString()));
        source.local = true;
        result.value = std::move(source);
    } else {
        result.error = {QStringLiteral("unresolvable"), QStringLiteral("The local track has no readable path")};
    }
    const Async::RequestId request = result.request;
    done(std::move(result));
    return request;
}

void LocalMediaResolver::cancel(Async::RequestId) {}
