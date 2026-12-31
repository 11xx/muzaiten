#pragma once

#include "domain/FilePlacements.h"
#include "domain/binding/PlacementWalk.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>

struct Track;

namespace muzaiten::domain::binding {

enum class ContentBasis { WholeFileSha256, WaveStereoPcm16Sha256, FlacStreamInfoMd5 };

inline constexpr std::string_view audioBasisName(ContentBasis basis)
{
    switch (basis) {
    case ContentBasis::WholeFileSha256: return "whole-file-sha256";
    case ContentBasis::WaveStereoPcm16Sha256: return "wav-pcm16-sha256";
    case ContentBasis::FlacStreamInfoMd5: return "flac-streaminfo-md5";
    }
    return {};
}

struct ContentMatch {
    ContentBasis basis;
    std::string sha256;
    // PCM /1 covers the complete interleaved signed 16-bit little-endian L/R
    // stream at the original sample rate; FlacStreamInfoMd5 carries the 32-hex
    // STREAMINFO MD5 of the unencoded interleaved PCM stream.
    std::uint32_t sampleRate = 0;
    std::uint64_t frames = 0;
    std::uint16_t channels = 0;
    std::uint16_t bitDepth = 0;
    bool operator==(const ContentMatch &) const = default;
};

inline constexpr std::uint64_t maxLocalBindingBytes = 32 * 1024 * 1024;
inline constexpr std::string_view adHocContentContinuityRule = "org.muzaiten.adhoc-content-continuity/1";
inline constexpr std::string_view adHocPromotionRule = "org.muzaiten.adhoc-promotion/1";

struct AdHocContentProof {
    std::optional<std::string> whole;
    std::optional<ContentMatch> audio;
    bool operator==(const AdHocContentProof &) const = default;
};

std::optional<AdHocContentProof> readAdHocContentProof(std::string_view nativePath, const ScanReadWitness &expected);

class FileContentProof {
public:
    static std::shared_ptr<const FileContentProof> read(const PendingFileRead &file,
        const ScanReadWitness &witness, const Track &track, std::atomic_uint64_t &bytesRead,
        const std::function<bool()> &cancelled);
    static std::shared_ptr<const FileContentProof> readVerified(std::string_view rootPath,
        std::string_view relativePath, const ScanReadWitness &witness, const Track &track,
        std::string_view expectedWhole);
    static std::optional<ContentMatch> readFlacStreamInfoMd5(int fd, std::uint64_t size);
    static bool isZeroMd5(std::string_view hex, std::uint64_t byteCount);
    static bool isSilentFlac(const ContentMatch &audio);
    // Also true for long audio that has not been compared with silence.
    static bool mayBeSilentFlac(const ContentMatch &audio, std::uint64_t fileSize);
    static bool isSilentWaveFile(std::string_view path);
    static std::optional<RootIdentity> observeRoot(std::string_view rootPath);
    static std::optional<RootIdentity> observeRoot(const PendingFileRead &file,
        const ScanReadWitness &witness);
    static std::optional<RootIdentity> observeRoot(std::string_view rootPath,
        std::string_view relativePath, const ScanReadWitness &witness);

    bool verifyLocation(std::string_view rootPath, std::string_view relativePath) const;

    const std::optional<ContentMatch> &whole() const { return m_whole; }
    const std::optional<ContentMatch> &pcm() const { return m_pcm; }
    const std::optional<ContentMatch> &audio() const { return m_audio; }
    std::span<const std::string> description() const { return m_fields; }
    std::int64_t duration() const { return m_duration; }
    const ScanReadWitness &witness() const { return m_witness; }
    RootIdentity root() const { return m_root; }

private:
    FileContentProof(std::optional<ContentMatch> whole, std::optional<ContentMatch> pcm,
        std::optional<ContentMatch> audio, std::array<std::string, 9> fields,
        std::int64_t duration, ScanReadWitness witness, RootIdentity root)
        : m_whole(std::move(whole)), m_pcm(std::move(pcm)), m_audio(std::move(audio)),
          m_fields(std::move(fields)), m_duration(duration), m_witness(witness), m_root(root) {}

    std::optional<ContentMatch> m_whole;
    std::optional<ContentMatch> m_pcm;
    std::optional<ContentMatch> m_audio;
    std::array<std::string, 9> m_fields;
    std::int64_t m_duration;
    ScanReadWitness m_witness;
    RootIdentity m_root;
};

}
