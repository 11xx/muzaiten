#pragma once

#include "core/Track.h"
#include "domain/DomainCommands.h"

#include <cstdint>

namespace muzaiten::scanner {

inline domain::FileTagCapture fileTagCaptureFromTrack(const Track &track)
{
    domain::FileTagCapture out;
    out.path = track.path;
    out.codec = track.codec;
    out.size = track.fileSize;
    out.modified = track.fileMtime;
    out.duration = track.durationMs;
    out.bitrate = track.bitrateKbps;
    out.sampleRate = track.sampleRateHz;
    out.channels = track.channels;
    out.bitDepth = track.bitDepth;
    out.archive = track.fullMetadataBlob;
    out.archiveSize = track.fullMetadataRawSize;
    out.hasError = !track.scanError.empty();
    return out;
}

} // namespace muzaiten::scanner
