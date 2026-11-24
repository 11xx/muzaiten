#pragma once

#include "domain/PortableStage.h"

#include <QJsonObject>

namespace muzaiten::domain {

struct LegacyPreparation {
    std::filesystem::path workspace;
    std::string operation, sourceIdentity, sourceDigest, mediaRoot;
};

struct LegacyPreparedRecords {
    std::unique_ptr<detail::PortableStage> stage;
    std::string listener, origin;
    QJsonObject preview;
};

using PrepareLegacyRecords = std::function<LegacyPreparedRecords()>;

CoreResult<QJsonObject> prepareLegacyPair(const LegacyPreparation &request,
    const PrepareLegacyRecords &records, const detail::PortableStop &stop);

}
