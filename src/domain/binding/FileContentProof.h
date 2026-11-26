#pragma once

#include "domain/FilePlacements.h"
#include "domain/binding/PlacementWalk.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>

struct Track;

namespace muzaiten::domain::binding {

enum class ContentBasis { WholeFileSha256, WaveStereoPcm16Sha256 };

struct ContentMatch {
    ContentBasis basis;
    std::string sha256;
    // PCM /1 covers the complete interleaved signed 16-bit little-endian L/R
    // stream at the original sample rate.
    std::uint32_t sampleRate = 0;
    std::uint64_t frames = 0;
    bool operator==(const ContentMatch &) const = default;
};

inline constexpr std::uint64_t maxLocalBindingBytes = 32 * 1024 * 1024;

class FileContentProof {
public:
    static std::shared_ptr<const FileContentProof> read(const PendingFileRead &file,
        const ScanReadWitness &witness, const Track &track, std::atomic_uint64_t &bytesRead,
        const std::function<bool()> &cancelled);
    static std::shared_ptr<const FileContentProof> readVerified(std::string_view rootPath,
        std::string_view relativePath, const ScanReadWitness &witness, const Track &track,
        std::string_view expectedWhole);
    static std::optional<RootIdentity> observeRoot(std::string_view rootPath);
    static std::optional<RootIdentity> observeRoot(const PendingFileRead &file,
        const ScanReadWitness &witness);
    static std::optional<RootIdentity> observeRoot(std::string_view rootPath,
        std::string_view relativePath, const ScanReadWitness &witness);

    bool verifyLocation(std::string_view rootPath, std::string_view relativePath) const;

    const ContentMatch &whole() const { return m_whole; }
    const std::optional<ContentMatch> &pcm() const { return m_pcm; }
    std::span<const std::string> description() const { return m_fields; }
    std::int64_t duration() const { return m_duration; }
    const ScanReadWitness &witness() const { return m_witness; }
    RootIdentity root() const { return m_root; }

private:
    FileContentProof(ContentMatch whole, std::optional<ContentMatch> pcm, std::array<std::string, 9> fields,
        std::int64_t duration, ScanReadWitness witness, RootIdentity root)
        : m_whole(std::move(whole)), m_pcm(std::move(pcm)), m_fields(std::move(fields)),
          m_duration(duration), m_witness(witness), m_root(root) {}

    ContentMatch m_whole;
    std::optional<ContentMatch> m_pcm;
    std::array<std::string, 9> m_fields;
    std::int64_t m_duration;
    ScanReadWitness m_witness;
    RootIdentity m_root;
};

}
