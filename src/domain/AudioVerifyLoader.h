#pragma once

#include "domain/RatingPublicationProof.h"

#include <cstdint>
#include <string>

namespace muzaiten::domain {

struct AudioVerifyProbeOutcome {
    RatingPublicationProof::AudioFrameProbeResult result =
        RatingPublicationProof::AudioFrameProbeResult::Inconclusive;
    bool moduleUnavailable = false;
    std::string error;
};

// Loads and validates the on-demand FFmpeg audio verification module once per
// resolved path. Returns false with an actionable diagnostic in errorOut when
// the module is missing, unreadable, fails dlopen, or mismatches the C ABI.
bool verifyAudioModuleAvailable(std::string *errorOut = nullptr);

// Probes fd for a decodable audio frame using the lazily loaded verification
// module. Fails closed with Inconclusive and moduleUnavailable=true whenever
// the module cannot be loaded so scans never record false invalid-file results.
AudioVerifyProbeOutcome probeAudioFdWithModule(
    int fd,
    const char *filenameHint,
    std::uint64_t maxBytesRead,
    int maxAudioPackets);

} // namespace muzaiten::domain
