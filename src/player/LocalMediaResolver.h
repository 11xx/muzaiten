#pragma once

#include "player/MediaResolver.h"

class LocalMediaResolver final : public MediaResolver {
public:
    using PathResolver = std::function<QString(const Track &)>;
    explicit LocalMediaResolver(PathResolver resolver = {});
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override;
    void cancel(Async::RequestId request) override;
private:
    PathResolver m_resolver;
    Async::RequestId m_nextRequest = 0;
};
