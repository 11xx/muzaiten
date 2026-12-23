#pragma once

#include "core/Track.h"
#include "domain/DomainCommands.h"

#include <cstdint>

namespace muzaiten::scanner {

inline domain::FileTagCapture fileTagCaptureFromTrack(const Track &track)
{
    domain::FileTagCapture out;
    out.path = track.path.toStdString();
    out.codec = track.codec.toStdString();
    out.size = track.fileSize;
    out.modified = track.fileMtime;
    out.duration = track.durationMs;
    out.bitrate = track.bitrateKbps;
    out.sampleRate = track.sampleRateHz;
    out.channels = track.channels;
    out.bitDepth = track.bitDepth;
    const auto *raw = reinterpret_cast<const std::uint8_t *>(track.fullMetadataBlob.constData());
    out.archive.assign(raw, raw + static_cast<std::size_t>(track.fullMetadataBlob.size()));
    out.archiveSize = track.fullMetadataRawSize;
    out.hasError = !track.scanError.isEmpty();
    return out;
}

} // namespace muzaiten::scanner
