#pragma once

#include "DocumentStructure.h"
#include "CodecError.h"

#include <array>
#include <filesystem>
#include <functional>

namespace muzaiten::musicdata {

using RevisionIdentity = std::variant<std::string, std::array<std::uint8_t, 32>>;

struct ReaderOptions {
    StructureOptions structure;
    // The graph of a million flat records needs about 350 MiB.
    std::size_t retainedBudget = 512ULL << 20;
    std::optional<RevisionIdentity> currentRevision;
    // Opens a document of the chain apart from the strict read, for a caller that
    // can open it more than once. Later documents are then read first for their
    // identities, and the chain keeps the fields of those records only instead of
    // the fields of every record.
    std::function<std::istream &(std::size_t)> preview;
    std::function<bool()> cancelled;
};

struct ClaimDiagnostic {
    std::string rule;
    std::string id;
    std::string parent;

    auto operator<=>(const ClaimDiagnostic &) const = default;
};

struct DocumentRead {
    Carrier carrier;
    std::vector<ClaimDiagnostic> diagnostics;
};

struct BundleRecoveryPoint {
    std::string generation;
    std::array<std::uint8_t, 32> digest;
};

class BundleChainError : public CodecError {
public:
    BundleChainError(std::string rule, std::optional<BundleRecoveryPoint> point)
        : CodecError("MLB-CHAIN"), cause(std::move(rule)), recoveryPoint(std::move(point)) {}

    std::string cause;
    std::optional<BundleRecoveryPoint> recoveryPoint;
};

// Streams are positioned at their labels. For MLB, ancestors must start at the root
// and end at the immediate predecessor. Diagnostics describe the input document.
// A result exists only after all supplied streams and their joins have been verified.
[[nodiscard]] DocumentRead readDocument(
    std::istream &input, ReaderOptions options = {},
    std::span<const std::reference_wrapper<std::istream>> ancestors = {});

[[nodiscard]] DocumentRead readDocumentFile(
    const std::filesystem::path &input, ReaderOptions options = {},
    std::span<const std::filesystem::path> ancestors = {});

}
