#pragma once

#include "scanner/CoreRatingMirror.h"

namespace muzaiten::scanner {

// The manifest is private to the selected Core installation. It identifies
// both inodes and both byte streams, even when the source name is vacant.
class RatingFilePublication {
public:
    enum class State { Matching, Published, Unchanged, Retry, Conflict, Blocked };

    static std::expected<RatingFilePublication, QString> prepare(const CoreRatingStage &stage);
    static std::expected<RatingFilePublication, QString> restore(const QByteArray &manifest);

    QByteArray manifest() const;
    const std::string &path() const { return sourcePath; }
    const ScanReadWitness &preparedFile() const { return output; }
    const FileRatingFields &expectedFields() const { return intendedFields; }

    // Only the fenced writer may substitute a stage. This does no streaming.
    State publish() const;

    // Worker operations. Recovery never publishes a previously staged output.
    State settle(std::optional<ScanReadWitness> *published = nullptr) const;
    void cleanup(State state) const;

private:
    std::string sourcePath, sideName;
    ScanReadWitness before, output;
    QByteArray beforeHash, outputHash, attributes, preservedHeader, preservedTail;
    FileRatingFields previousFields, intendedFields;
    std::uint64_t parentDevice = 0, parentInode = 0, sideInode = 0;
};

}
