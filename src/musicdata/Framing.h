#pragma once

#include "Cbor.h"

#include <iosfwd>
#include <optional>

namespace muzaiten::musicdata {

enum class Carrier { Mzt, Mhm, Mlb };

inline constexpr std::size_t carrierLabelBytes = 12;
inline constexpr std::size_t maxFrameBytes = 4 * 1024 * 1024;
inline constexpr std::size_t maxWindowBytes = 8 * 1024 * 1024;

class FrameReader {
public:
    explicit FrameReader(std::istream &input, std::optional<std::uint64_t> decodedBudget = {});
    FrameReader(const FrameReader &) = delete;
    FrameReader &operator=(const FrameReader &) = delete;

    [[nodiscard]] Carrier carrier() const { return kind; }
    [[nodiscard]] std::optional<std::uint64_t> remainingDecodedBudget() const { return remaining; }
    // A frame contains only complete, checked records. Drain to nullopt to establish exhaustion.
    [[nodiscard]] std::optional<Bytes> nextFrame();

private:
    std::istream &input;
    std::optional<std::uint64_t> remaining;
    Carrier kind;
    bool first = true;
    bool exhausted = false;
    bool failed = false;
};

class FrameWriter {
public:
    explicit FrameWriter(std::ostream &output, Carrier carrier, int compressionLevel = 3);
    FrameWriter(const FrameWriter &) = delete;
    FrameWriter &operator=(const FrameWriter &) = delete;

    void writeRecord(ByteView record);
    // Finishes pending frames. The caller owns the stream and any publication of its contents.
    void finish();

private:
    void writeFrame(ByteView contents);

    std::ostream &output;
    Carrier kind;
    int level;
    Bytes pending;
    bool first = true;
    bool finished = false;
    bool failed = false;
};

}
