#include "Framing.h"

#include "CodecError.h"

#include <algorithm>
#include <array>
#include <istream>
#include <ostream>
#include <ranges>
#include <zstd.h>
#include <zstd_errors.h>

namespace muzaiten::musicdata {
namespace {

constexpr unsigned windowLog = 23;
static_assert((1U << windowLog) == maxWindowBytes);
constexpr std::size_t maxBlockBytes = 128 * 1024;
constexpr std::size_t targetFrameBytes = 64 * 1024;
constexpr std::array<std::uint8_t, 4> frameMagic{0x28, 0xb5, 0x2f, 0xfd};

struct Label {
    Carrier kind;
    std::string_view name;
    std::array<std::uint8_t, carrierLabelBytes> bytes;
};

constexpr Label labels[]{
    {Carrier::Mzt, "mzt", {0xd9, 0xd9, 0xf8, 0xda, 'm', 'z', 't', '1', 'C', 'B', 'O', 'R'}},
    {Carrier::Mhm, "mhm", {0xd9, 0xd9, 0xf8, 0xda, 'm', 'h', 'm', '1', 'C', 'B', 'O', 'R'}},
    {Carrier::Mlb, "mlb", {0xd9, 0xd9, 0xf8, 0xda, 'm', 'l', 'b', '1', 'C', 'B', 'O', 'R'}},
};

const Label &labelFor(Carrier kind)
{
    for (const auto &label : labels) {
        if (label.kind == kind)
            return label;
    }
    throw CodecError("FRAME-MAGIC");
}

void readExact(std::istream &input, std::span<std::uint8_t> bytes)
{
    try {
        if (input.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return;
    } catch (const std::ios_base::failure &) {
    }
    throw CodecError(input.bad() || !input.eof() ? "FRAME-IO" : "FRAME-TRUNCATED");
}

int readFirst(std::istream &input)
{
    try {
        const auto byte = input.get();
        if (byte != std::istream::traits_type::eof())
            return byte;
    } catch (const std::ios_base::failure &) {
    }
    if (input.bad() || !input.eof())
        throw CodecError("FRAME-IO");
    return std::istream::traits_type::eof();
}

void writeExact(std::ostream &output, ByteView bytes)
{
    try {
        if (output.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
            return;
    } catch (const std::ios_base::failure &) {
    }
    throw CodecError("FRAME-IO");
}

Carrier readLabel(std::istream &input)
{
    std::array<std::uint8_t, carrierLabelBytes> raw;
    readExact(input, raw);
    for (const auto &label : labels) {
        if (raw == label.bytes)
            return label.kind;
    }
    raw[7] = '1';
    for (const auto &label : labels) {
        if (raw == label.bytes)
            throw CodecError("FRAME-MAJOR");
    }
    throw CodecError("FRAME-MAGIC");
}

std::uint64_t littleEndian(ByteView bytes)
{
    std::uint64_t value = 0;
    for (auto byte : bytes | std::views::reverse)
        value = (value << 8) | byte;
    return value;
}

std::size_t checkZstd(std::size_t result)
{
    if (ZSTD_isError(result)) {
        const auto code = ZSTD_getErrorCode(result);
        if (code == ZSTD_error_checksum_wrong)
            throw CodecError("FRAME-CHECKSUM");
        if (code == ZSTD_error_memory_allocation)
            throw CodecError("RESOURCE-REFUSED");
        throw CodecError("FRAME-ZSTD");
    }
    return result;
}

Bytes readFrame(std::istream &input, std::uint8_t firstByte, std::optional<std::uint64_t> &remaining)
{
    std::array<std::uint8_t, 14> header;
    header[0] = firstByte;
    readExact(input, std::span(header).subspan(1, 3));
    if (!std::ranges::equal(std::span(header).first(4), frameMagic))
        throw CodecError("FRAME-NOT-ZSTD");
    readExact(input, std::span(header).subspan(4, 1));
    const auto descriptor = header[4];
    if (descriptor & 0x18)
        throw CodecError("FRAME-NOT-ZSTD");
    if (!(descriptor & 4))
        throw CodecError("FRAME-NO-CHECKSUM");
    if (descriptor & 3)
        throw CodecError("FRAME-DICTIONARY");

    const bool singleSegment = descriptor & 0x20;
    std::size_t headerSize = 5;
    if (!singleSegment) {
        readExact(input, std::span(header).subspan(headerSize, 1));
        const auto window = header[headerSize++];
        const auto base = std::uint64_t{1} << (10 + (window >> 3));
        if (base + (base >> 3) * (window & 7) > maxWindowBytes)
            throw CodecError("FRAME-WINDOW");
    }
    const unsigned sizeFlag = descriptor >> 6;
    if (!sizeFlag && !singleSegment)
        throw CodecError("FRAME-NO-CONTENT-SIZE");
    const auto sizeField = std::span(header).subspan(headerSize, 1U << sizeFlag);
    readExact(input, sizeField);
    headerSize += sizeField.size();
    const auto declared = littleEndian(sizeField) + (sizeFlag == 1 ? 256 : 0);
    if (declared == 0)
        throw CodecError("FRAME-EMPTY");
    if (declared > maxFrameBytes)
        throw CodecError("FRAME-OVER-BOUND");
    if (remaining) {
        if (declared > *remaining)
            throw CodecError("RESOURCE-REFUSED");
        *remaining -= declared;
    }

    std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> decoder(ZSTD_createDCtx(), ZSTD_freeDCtx);
    if (!decoder)
        throw CodecError("RESOURCE-REFUSED");
    checkZstd(ZSTD_DCtx_setParameter(decoder.get(), ZSTD_d_windowLogMax, windowLog));
    Bytes result(static_cast<std::size_t>(declared) + 1);
    ZSTD_outBuffer output{result.data(), result.size(), 0};
    const auto feed = [&](ByteView bytes) {
        ZSTD_inBuffer buffer{bytes.data(), bytes.size(), 0};
        const auto hint = checkZstd(ZSTD_decompressStream(decoder.get(), &output, &buffer));
        if (output.pos > declared)
            throw CodecError("FRAME-OVER-BOUND");
        if (buffer.pos != buffer.size)
            throw CodecError("FRAME-ZSTD");
        return hint;
    };
    const auto feedBody = [&](ByteView bytes) {
        if (feed(bytes) == 0)
            throw CodecError("FRAME-ZSTD");
    };
    feedBody(std::span(header).first(headerSize));

    Bytes block(maxBlockBytes);
    // Cap total compressed input bytes and block count per frame so crafted
    // zero-length raw/RLE block streams cannot spin indefinitely bypassing
    // decodedBudget.
    const std::uint64_t maxBlocks = (declared / 16) + 1024;
    const std::uint64_t maxCompressedBytes = declared + maxBlockBytes + 65536;
    std::uint64_t blockCount = 0;
    std::uint64_t compressedBytes = headerSize;
    for (;;) {
        if (++blockCount > maxBlocks)
            throw CodecError("FRAME-BLOCK");
        std::array<std::uint8_t, 3> blockHeader;
        readExact(input, blockHeader);
        const auto bits = littleEndian(blockHeader);
        const auto kind = (bits >> 1) & 3;
        const auto length = bits >> 3;
        if (kind == 3 || length > maxBlockBytes)
            throw CodecError("FRAME-BLOCK");
        const auto payloadSize = kind == 1 ? std::size_t{1} : static_cast<std::size_t>(length);
        compressedBytes += 3 + payloadSize;
        if (compressedBytes > maxCompressedBytes)
            throw CodecError("FRAME-OVER-BOUND");
        feedBody(blockHeader);
        const auto payload = std::span(block).first(payloadSize);
        if (!payload.empty()) {
            readExact(input, payload);
            feedBody(payload);
        }
        if (bits & 1)
            break;
    }
    std::array<std::uint8_t, 4> checksum;
    readExact(input, checksum);
    if (feed(checksum) != 0 || output.pos != declared)
        throw CodecError("FRAME-ZSTD");
    result.resize(output.pos);
    return result;
}

Bytes compressFrame(ByteView contents, int level)
{
    std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> encoder(ZSTD_createCCtx(), ZSTD_freeCCtx);
    if (!encoder)
        throw CodecError("RESOURCE-REFUSED");
    checkZstd(ZSTD_CCtx_setParameter(encoder.get(), ZSTD_c_compressionLevel, level));
    checkZstd(ZSTD_CCtx_setParameter(encoder.get(), ZSTD_c_windowLog, windowLog));
    checkZstd(ZSTD_CCtx_setParameter(encoder.get(), ZSTD_c_contentSizeFlag, 1));
    checkZstd(ZSTD_CCtx_setParameter(encoder.get(), ZSTD_c_checksumFlag, 1));
    Bytes frame(ZSTD_compressBound(contents.size()));
    frame.resize(checkZstd(ZSTD_compress2(encoder.get(), frame.data(), frame.size(),
                                        contents.data(), contents.size())));
    return frame;
}

}

FrameReader::FrameReader(std::istream &stream, std::optional<std::uint64_t> decodedBudget)
    : input(stream), remaining(decodedBudget), kind(readLabel(stream))
{
}

std::optional<Bytes> FrameReader::nextFrame()
{
    if (failed)
        throw CodecError("FRAME-READER-FAILED");
    if (exhausted)
        return std::nullopt;
    failed = true;
    const auto byte = readFirst(input);
    if (byte == std::istream::traits_type::eof()) {
        if (first)
            throw CodecError("FRAME-FIRST-NOT-HEADER");
        exhausted = true;
        failed = false;
        return std::nullopt;
    }

    auto bytes = readFrame(input, static_cast<std::uint8_t>(byte), remaining);
    auto records = ByteView(bytes);
    if (first) {
        if (recordSize(records) != records.size())
            throw CodecError("FRAME-FIRST-NOT-HEADER");
        checkCarrierHeader(records, labelFor(kind).name);
        first = false;
    } else {
        while (!records.empty())
            records = records.subspan(recordSize(records));
    }
    failed = false;
    return bytes;
}

FrameWriter::FrameWriter(std::ostream &stream, Carrier carrier, int compressionLevel)
    : output(stream), kind(carrier), level(compressionLevel)
{
    (void)labelFor(kind);
}

void FrameWriter::writeFrame(ByteView contents)
{
    const auto compressed = compressFrame(contents, level);
    failed = true;
    if (first)
        writeExact(output, labelFor(kind).bytes);
    writeExact(output, compressed);
    failed = false;
}

void FrameWriter::writeRecord(ByteView record)
{
    if (finished || failed)
        throw CodecError("FRAME-WRITER-CLOSED");
    if (record.empty())
        throw CodecError("FRAME-EMPTY");
    if (record.size() > maxFrameBytes)
        throw CodecError("FRAME-OVER-BOUND");
    if (recordSize(record) != record.size())
        throw CodecError("CBOR-TRAILING");
    if (first) {
        checkCarrierHeader(record, labelFor(kind).name);
        writeFrame(record);
        first = false;
        return;
    }
    if (!pending.empty() && pending.size() + record.size() > targetFrameBytes) {
        writeFrame(pending);
        pending.clear();
    }
    pending.insert(pending.end(), record.begin(), record.end());
}

void FrameWriter::finish()
{
    if (failed)
        throw CodecError("FRAME-WRITER-CLOSED");
    if (first)
        throw CodecError("FRAME-FIRST-NOT-HEADER");
    if (!pending.empty()) {
        writeFrame(pending);
        pending.clear();
    }
    finished = true;
}

}
