#pragma once

#include "player/MediaResolver.h"

#include <functional>
#include <string>

class LocalMediaResolver final : public MediaResolver {
public:
    using PathResolver = std::function<std::string(const Track &)>;
    explicit LocalMediaResolver(PathResolver resolver = {});
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override;
    void cancel(Async::RequestId request) override;
private:
    PathResolver m_resolver;
    Async::RequestId m_nextRequest = 0;
};
