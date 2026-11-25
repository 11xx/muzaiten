#pragma once

#include "core/FileRatingObservation.h"
#include "core/ScanFile.h"

#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace muzaiten::domain {

struct RatingPublicationProof {
    std::string sourcePath, sideName;
    ScanReadWitness before, output;
    QByteArray beforeHash, outputHash, attributes, preservedHeader, preservedTail;
    FileRatingFields previousFields, intendedFields;
    std::uint64_t parentDevice = 0, parentInode = 0, sideInode = 0;
    bool retired = false;

    static bool validName(std::string_view name);
    QByteArray manifest() const;
    static std::expected<RatingPublicationProof, QString> restore(const QByteArray &manifest);
    std::string originalBackupPath() const;
    std::string preservedOriginalPath() const;
    bool verifyAnchoredWitness(const ScanReadWitness &expected) const;
    bool scanRootReachable(std::string_view rootPath,
        std::string_view expectedRootDevice = {}, std::string_view expectedRootInode = {},
        std::span<const std::pair<std::string, std::string>> confirmedRoots = {}) const;
};

}
