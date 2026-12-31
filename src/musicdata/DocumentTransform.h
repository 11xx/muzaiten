#pragma once

#include "DocumentReader.h"

namespace muzaiten::musicdata {

struct TransformLimits {
    std::uint64_t serializedBytes = 2ULL << 30;
    std::uint64_t stageBytes = 512ULL << 20;
    std::uint64_t outputBytes = 512ULL << 20;
    std::size_t retainedBytes = 512ULL << 20;
    std::size_t twinLineBytes = 32ULL << 20;
};

struct TransformOptions {
    ReaderOptions reader;
    TransformLimits limits;
    std::function<bool()> cancelled;
};

struct TransformReport {
    std::uint64_t serializedBytes = 0;
    std::uint64_t stagedBytes = 0;
    std::uint64_t emittedBytes = 0;
    std::size_t peakRetainedBytes = 0;
    std::uint64_t omittedRecords = 0;
    bool historyOmitted = false;
    bool playlistFieldsWithheld = false;
};

struct SharingOptions {
    bool includePersonal = false;
    bool includeUnclassified = false;
    bool includePublic = false;
};

// File outputs are newly created atomically. An empty dump destination uses
// the supplied stream, after the checked twin is staged to completion.
TransformReport dumpDocumentTwin(const std::filesystem::path &input,
    const std::filesystem::path &destination, std::ostream &stream, const TransformOptions &options = {},
    std::span<const std::filesystem::path> ancestors = {});
TransformReport buildDocumentTwin(const std::filesystem::path &input,
    const std::filesystem::path &destination, const TransformOptions &options = {},
    std::span<const std::filesystem::path> ancestors = {});
TransformReport extractPlaylistSection(const std::filesystem::path &input, std::string_view playlist,
    const std::filesystem::path &destination, const TransformOptions &options = {},
    std::span<const std::filesystem::path> ancestors = {});
TransformReport projectSharingDocument(const std::filesystem::path &input,
    const std::filesystem::path &destination, SharingOptions sharing = {}, const TransformOptions &options = {});

inline constexpr std::uint64_t mztRouteSerializedLimit = 1ULL << 30;

// Application MZT ingress policy. The independent strict reader accepts all
// carriers and leaves serialized admission to its caller.
DocumentRead readMztForImport(const std::filesystem::path &input, const ReaderOptions &reader = {},
    const std::function<bool()> &cancelled = {}, std::uint64_t serializedLimit = mztRouteSerializedLimit);

}
