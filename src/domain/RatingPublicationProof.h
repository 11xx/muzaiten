#pragma once

#include "core/FileRatingObservation.h"
#include "core/ScanFile.h"
#include "domain/RatingIntents.h"

#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace muzaiten::domain {

struct RatingPublicationProof {
    struct NestedMount {
        std::string relativePath;
        std::uint64_t device = 0, inode = 0;
        bool operator==(const NestedMount &) const = default;
    };
    struct DirectoryMountInfo {
        std::uint64_t device = 0;
        std::uint64_t inode = 0;
        std::uint64_t mountId = 0;
        std::uint32_t mountIdMask = 0;
    };
    using DirectoryMountStatFn = std::optional<DirectoryMountInfo>(*)(int dirFd);

    std::string sourcePath, sideName;
    ScanReadWitness before, output;
    std::string beforeHash, outputHash, attributes, preservedHeader, preservedTail;
    FileRatingFields previousFields, intendedFields;
    std::uint64_t parentDevice = 0, parentInode = 0, sideInode = 0;
    bool retired = false;
    bool nestedMountsObserved = false;
    std::vector<NestedMount> nestedMounts = {};

    enum class AudioFrameProbeResult {
        Decodable,
        NoDecodableAudio,
        Inconclusive,
    };

    static bool validName(std::string_view name);
    static std::optional<std::vector<NestedMount>> observeNestedMounts(
        std::string_view rootPath, std::string_view sourcePath,
        std::uint64_t expectedParentDevice = 0, std::uint64_t expectedParentInode = 0,
        DirectoryMountStatFn statDir = nullptr);
    static bool verifyAnchoredParent(
        std::string_view rootPath, std::string_view sourcePath,
        std::uint64_t expectedParentDevice = 0, std::uint64_t expectedParentInode = 0);
    static bool verifyAudioModuleAvailable(std::string *errorOut = nullptr);
    static AudioFrameProbeResult probeDecodableAudioFrame(int fd, const char *filenameHint = nullptr,
        std::uint64_t maxBytesRead = 128ull * 1024 * 1024, int maxAudioPackets = 1024);
    static bool hasDecodableAudioFrame(int fd, const char *filenameHint = nullptr);
    std::string manifest() const;
    static std::expected<RatingPublicationProof, std::string> restore(std::string_view manifest);
    std::string originalBackupPath() const;
    std::string preservedOriginalPath() const;
    bool verifyAnchoredWitness(const ScanReadWitness &expected) const;
    std::optional<RatingConflictWitness> observeConflictWitness(std::string_view rootPath = {}) const;
    bool matchesIntactLayout(const RatingConflictWitness &live) const;
    bool scanRootReachable(std::string_view rootPath,
        std::string_view expectedRootDevice = {}, std::string_view expectedRootInode = {},
        std::span<const std::pair<std::string, std::string>> confirmedRoots = {},
        DirectoryMountStatFn statNode = nullptr) const;
};

}
