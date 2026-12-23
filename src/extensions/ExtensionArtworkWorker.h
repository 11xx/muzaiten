#pragma once

#include "extensions/ExtensionArtwork.h"
#include "native/Deadline.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ExtensionArtwork {
struct Root;
struct Permit {
    muzaiten::native::Deadline deadline{deadlineMs};
    std::atomic_bool canceled = false;
    bool active() const { return !canceled && !deadline.hasExpired(); }
};
struct StagedFile {
    std::string path, mime;
    std::vector<std::uint8_t> sha256;
    std::size_t size;
};
struct CheckedImage {
    Image image;
    std::string error;
};

std::shared_ptr<const Root> pinRoot(const std::string &path, const Permit &permit);
bool rootMatchesPath(const Root &root, const std::string &path);
std::optional<StagedFile> stagedFile(const muzaiten::native::Json &value, std::string_view ticket, std::string &error);
CheckedImage verify(const Root &root, const StagedFile &file, const ExtensionCatalogue::Artwork &descriptor,
                    const Permit &permit, std::optional<Size> rendition = {});

using DecodeHook = std::function<void(const Permit &)>;
DecodeHook setDecodeHookForTesting(DecodeHook hook);
} // namespace ExtensionArtwork
