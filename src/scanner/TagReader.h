#pragma once

#include "core/MetadataBlob.h"
#include "core/ScanFile.h"
#include "core/Track.h"

#include <optional>
#include <string>

namespace TagLib { class IOStream; }

class TagReader final {
public:
    // Reads curated fields into the returned Track. When fullMetadata is
    // non-null, it is additionally populated with the complete tag set and
    // technical audio properties (no images).
    Track read(const std::string &path, MetadataBlob::FullMetadata *fullMetadata = nullptr) const;

    // An isolated capture is attributed to the native file descriptor read.
    // When `inconclusive` is provided, it is set to true if the read failed
    // due to an inconclusive or transient I/O/probe error rather than a
    // confirmed content mismatch or absence of decodable audio.
    std::optional<ScanReadWitness> readObserved(const std::string &nativePath,
        const ScanFileSignature &expected, Track &track, MetadataBlob::FullMetadata &fullMetadata,
        bool rejectSymlinkAncestors = false, bool *inconclusive = nullptr) const;

    // Project fields from the property map recorded by an isolated capture.
    static void applyCapturedTags(Track &track, const MetadataBlob::FullMetadata &capture);

    // Path currently being read on the calling thread, or empty when no read is in
    // progress. TagLib emits its debug warnings synchronously on the reading
    // thread, so the debug listener can use this (thread-local) to attribute each
    // warning to the offending file. See TagLibQtDebugListener.
    static std::string currentScanFile();

private:
    Track readStream(const std::string &path, TagLib::IOStream &stream, MetadataBlob::FullMetadata *fullMetadata,
        const ScanFileSignature *signature = nullptr) const;
};
