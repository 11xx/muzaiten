#pragma once

#include "domain/CoreStore.h"
#include "domain/binding/PlacementWalk.h"

#include <array>

namespace muzaiten::domain::binding {

inline constexpr std::string_view localMoveRule = "org.muzaiten.local-move/1";
inline constexpr std::string_view restoredBindingRule = "org.muzaiten.restored-binding/1";
inline constexpr std::uint64_t maxLocalBindingBytes = 32 * 1024 * 1024;

struct LocalBindingCoordinate {
    FileScanToken scan;
    std::string root;
    FilePlacement placement;
};

struct LocalBindingTarget {
    std::string recording, subject;
    std::optional<std::string> edition;
};

enum class LocalBindingStatus {
    Qualified, Disabled, Incomplete, Stale, Cancelled, ChangeLimit, ReadLimit,
    SourceUnverified, SourceStillPresent, NoCandidate, InsufficientContent, ConflictingEvidence,
    Ambiguous, AlreadyBound, RestoreProvenanceUnknown
};

enum class ContentBasis { WholeFileSha256, WaveStereoPcm16Sha256 };

struct ContentMatch {
    ContentBasis basis;
    std::string sha256;
    // PCM /1 is interleaved signed little-endian 16-bit L/R at the given
    // source rate. Frame count specifies the entire decoded coverage.
    std::uint32_t sampleRate = 0;
    std::uint64_t frames = 0;
    bool operator==(const ContentMatch &) const = default;
};

struct LocalBindingPreview {
    LocalBindingStatus status = LocalBindingStatus::Incomplete;
    std::uint64_t frontier = 0;
    std::string_view rule;
    std::string formerFile;
    std::optional<LocalBindingCoordinate> former;
    std::vector<LocalBindingCoordinate> candidates;
    std::optional<LocalBindingTarget> target;
    std::vector<std::string> sourceHeads;
    std::vector<std::string_view> corroboratedFields;
    std::optional<ContentMatch> witness;
    std::optional<LinkKey> addition;
    std::uint64_t bytesRead = 0;
};

struct LocalBindingPolicy {
    bool enabled = false;
    std::size_t changeLimit = 0;
};

// Scoped to an immutable local generation and its selected committed cut.
class LocalBindingCut {
public:
    static CoreResult<LocalBindingCut> seal(const CoreStore &core, std::uint64_t acceptedFrontier, std::vector<PlacementWalk> walks);
    std::uint64_t frontier() const { return cut; }

private:
    friend class LocalBindingReader;
    LocalBindingCut() = default;
    std::uint64_t cut = 0;
    std::string generation, stamp;
    std::vector<PlacementWalk> walks;
};

class HeldLocalSource {
public:
    const LocalBindingCoordinate &coordinate() const { return former; }

private:
    friend class LocalBindingReader;
    struct RootDirectory;
    HeldLocalSource(LocalBindingCoordinate coordinate, RootIdentity root, LocalBindingTarget destination)
        : former(std::move(coordinate)), originalRoot(root), target(std::move(destination)) {}
    LocalBindingCoordinate former;
    RootIdentity originalRoot;
    std::shared_ptr<const RootDirectory> rootDirectory;
    LocalBindingTarget target;
    std::vector<std::string> sourceHeads;
    ContentMatch wholeFile;
    std::optional<ContentMatch> pcm;
    std::array<std::string, 9> fields;
    std::int64_t duration = 0;
};

// The caller sequences the real coordinator and scanner on the selected roots.
// These previews return proposals at a cut and own no revisions or write route.
class LocalBindingReader {
public:
    static CoreResult<HeldLocalSource> hold(const CoreStore &core, const LocalBindingCut &cut,
        std::string_view root, std::string_view path, const LocalBindingTarget &target,
        const std::function<bool()> &cancelled = {});

    static CoreResult<LocalBindingPreview> move(const CorePath &core, const LocalBindingCut &cut,
        const HeldLocalSource &source, LocalBindingPolicy policy, const std::function<bool()> &cancelled = {});

    static CoreResult<LocalBindingPreview> restore(const CorePath &core, const LocalBindingCut &cut,
        const LinkKey &former, const LocalBindingTarget &target, const HeldLocalSource *local,
        LocalBindingPolicy policy, const std::function<bool()> &cancelled = {});
};

}
