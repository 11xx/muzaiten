#pragma once

#include "core/AsyncResult.h"
#include "core/Track.h"

#include <QJsonObject>
#include <QUrl>
#include <functional>

enum class ResolvePurpose { Play, PrepareNext };
struct PlayableSource {
    QUrl url;
    qint64 expiresAtMs = 0;
    QJsonObject reportContext;
    bool local = true;
};
class MediaResolver {
public:
    using Done = std::function<void(Async::Result<PlayableSource>)>;
    virtual ~MediaResolver() = default;
    virtual Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) = 0;
    virtual void cancel(Async::RequestId request) = 0;
};
