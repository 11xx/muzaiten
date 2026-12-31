#pragma once

#include "fs/LinkRoot.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>

// Asks music storage about a file for a caller that must not wait for a disk to
// spin up or for a network share to come back. The question runs on a thread of
// its own, because a system call on dead storage cannot be interrupted.
//
// One question may be outstanding. Until it ends, others are unanswered at once,
// so a caller that asks about many files waits only for the first.
class StorageProbe final {
public:
    // Longer than a disk that is awake takes, shorter than a person notices.
    static constexpr std::chrono::milliseconds kPrompt{15};

    // Nothing when the storage does not answer in time.
    std::optional<PathResolution> resolve(PathResolver resolver, std::string path, PathUse use);

private:
    struct Question;
    std::shared_ptr<Question> m_outstanding;
};
