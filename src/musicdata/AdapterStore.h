#pragma once

#include "DocumentTransform.h"

namespace muzaiten::musicdata {

struct AdapterOptions {
    TransformOptions io;
    std::uint64_t mztBytes = mztRouteSerializedLimit;
    std::uint64_t decodedBytes = 512ULL << 20;
};

enum class ImportOutcome { Absorbed, Proposal };

void initAdapterStore(const std::filesystem::path &state, const AdapterOptions &options = {});
ImportOutcome importAdapterDocument(const std::filesystem::path &state, const std::filesystem::path &input,
    const AdapterOptions &options = {});
TransformReport exportAdapterPlaylist(const std::filesystem::path &state, std::string_view playlist,
    const std::filesystem::path &output, const AdapterOptions &options = {});

struct AdapterDocument {
    std::array<std::uint8_t, 32> digest;
    Carrier carrier;
    ImportOutcome outcome;
};

// A visit sees one committed snapshot. Each source includes its original
// header and trailer. Record spans are borrowed for the duration of the call.
using AdapterSourceVisitor = std::function<void(const AdapterDocument &, ByteView)>;
using AdapterHoldingVisitor = std::function<void(ByteView)>;
void visitAdapterState(const std::filesystem::path &state, const AdapterSourceVisitor &source,
    const AdapterHoldingVisitor &holding, const AdapterOptions &options = {});

}
