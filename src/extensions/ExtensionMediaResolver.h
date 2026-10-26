#pragma once

#include "player/MediaResolver.h"

class ExtensionMediaResolver final : public MediaResolver {
public:
    using Request = std::function<Async::RequestId(QString, QString, QJsonObject,
                                                  std::function<void(Async::Result<QJsonObject>)>)>;
    ExtensionMediaResolver(Request request, std::function<void(Async::RequestId)> cancel);
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override;
    void cancel(Async::RequestId request) override;
private:
    Request m_request;
    std::function<void(Async::RequestId)> m_cancel;
};
