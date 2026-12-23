#pragma once

#include "domain/RatingPublicationProof.h"
#include "scanner/CoreRatingMirror.h"

#include <expected>
#include <string>
#include <string_view>

namespace muzaiten::scanner {

// The manifest is private to the selected Core installation. It identifies
// both inodes and both byte streams, even when the source name is vacant.
class RatingFilePublication : private domain::RatingPublicationProof {
public:
    enum class State { Matching, Published, Unchanged, Retry, Conflict, Blocked };

    static std::expected<RatingFilePublication, std::string> prepare(const CoreRatingStage &stage,
        domain::RatingPublicationProof::DirectoryMountStatFn statNode = nullptr);
    static std::expected<RatingFilePublication, std::string> restore(std::string_view manifest);

    using RatingPublicationProof::manifest;
    using RatingPublicationProof::observeConflictWitness;
    using RatingPublicationProof::originalBackupPath;
    using RatingPublicationProof::preservedOriginalPath;
    using RatingPublicationProof::scanRootReachable;
    const std::string &path() const { return sourcePath; }
    bool hasStage() const { return !sideName.empty(); }
    const ScanReadWitness &preparedFile() const { return output; }
    const std::string &outputDigest() const { return outputHash; }
    const FileRatingFields &expectedFields() const { return intendedFields; }

    // Only the fenced writer may substitute a stage. This does no streaming.
    State publish() const;

    // Worker operations. Recovery never publishes a previously staged output.
    using SyncFn = int (*)(int fd);
    State settle(std::optional<ScanReadWitness> *published = nullptr,
        bool *untouched = nullptr, std::string *preservedOriginal = nullptr,
        SyncFn syncDir = nullptr, std::string *deferReason = nullptr) const;
    bool cleanup(State state) const;
    bool retireOriginal() const;

};

}
