#include "domain/AudioVerifyModuleAbi.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

void writeError(char *buf, std::size_t bufSize, std::string_view msg) noexcept
{
    if (!buf || bufSize == 0)
        return;
    const std::size_t n = std::min(msg.size(), bufSize - 1);
    if (n > 0)
        std::memcpy(buf, msg.data(), n);
    buf[n] = '\0';
}

ssize_t preadAt(int fd, std::uint8_t *buf, std::size_t want, std::int64_t offset, int &ioError)
{
    std::size_t total = 0;
    while (total < want) {
        const ssize_t got = pread(fd, buf + total, want - total,
            static_cast<off_t>(offset + static_cast<std::int64_t>(total)));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            ioError = errno != 0 ? errno : EIO;
            return -1;
        }
        if (got == 0)
            break;
        total += static_cast<std::size_t>(got);
    }
    return static_cast<ssize_t>(total);
}

struct FdAudioIoState {
    int fd = -1;
    std::int64_t physicalSize = 0;
    std::array<std::uint8_t, 42> prefix = {};
    std::int64_t prefixSize = 0;
    std::int64_t bodyOffset = 0;
    std::int64_t logicalSize = 0;
    std::int64_t offset = 0;
    std::uint64_t bytesRead = 0;
    std::uint64_t maxBytesRead = 128ull * 1024 * 1024;
    int ioError = 0;
    bool budgetExhausted = false;
};

int readFdAudioPacket(void *opaque, std::uint8_t *buf, int bufSize)
{
    auto *state = static_cast<FdAudioIoState *>(opaque);
    if (!state || bufSize <= 0 || state->offset < 0)
        return AVERROR(EINVAL);
    if (state->offset >= state->logicalSize)
        return AVERROR_EOF;
    std::size_t total = 0;
    if (state->offset < state->prefixSize) {
        const auto avail = static_cast<std::size_t>(state->prefixSize - state->offset);
        const auto want = std::min<std::size_t>(static_cast<std::size_t>(bufSize), avail);
        std::memcpy(buf, state->prefix.data() + state->offset, want);
        state->offset += static_cast<std::int64_t>(want);
        total += want;
        if (total == static_cast<std::size_t>(bufSize) || state->offset >= state->logicalSize)
            return static_cast<int>(total);
    }
    if (state->bytesRead >= state->maxBytesRead) {
        state->budgetExhausted = true;
        return total > 0 ? static_cast<int>(total) : AVERROR_EOF;
    }
    const auto remainingBudget = state->maxBytesRead - state->bytesRead;
    const auto remainingLogical = static_cast<std::uint64_t>(state->logicalSize - state->offset);
    const auto desired = std::min<std::uint64_t>(static_cast<std::uint64_t>(bufSize) - total, remainingLogical);
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(desired, remainingBudget));
    if (want == 0) {
        if (desired > 0)
            state->budgetExhausted = true;
        return total > 0 ? static_cast<int>(total) : AVERROR_EOF;
    }
    const std::int64_t physOffset = state->bodyOffset + (state->offset - state->prefixSize);
    for (;;) {
        const ssize_t got = pread(state->fd, buf + total, want, static_cast<off_t>(physOffset));
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            state->ioError = errno != 0 ? errno : EIO;
            return total > 0 ? static_cast<int>(total) : AVERROR(state->ioError);
        }
        if (got == 0)
            return total > 0 ? static_cast<int>(total) : AVERROR_EOF;
        state->offset += got;
        state->bytesRead += static_cast<std::uint64_t>(got);
        total += static_cast<std::size_t>(got);
        if (state->bytesRead >= state->maxBytesRead && state->offset < state->logicalSize)
            state->budgetExhausted = true;
        return static_cast<int>(total);
    }
}

std::int64_t seekFdAudioPacket(void *opaque, std::int64_t offset, int whence)
{
    auto *state = static_cast<FdAudioIoState *>(opaque);
    if (!state)
        return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE)
        return state->logicalSize;
    const int mode = whence & ~AVSEEK_FORCE;
    std::int64_t target = 0;
    if (mode == SEEK_SET)
        target = offset;
    else if (mode == SEEK_CUR)
        target = state->offset + offset;
    else if (mode == SEEK_END)
        target = state->logicalSize + offset;
    else
        return AVERROR(EINVAL);
    if (target < 0 || target > state->logicalSize)
        return AVERROR(EINVAL);
    state->offset = target;
    return state->offset;
}

} // namespace

extern "C" {

MZT_AUDIO_VERIFY_EXPORT uint32_t mzt_audio_verify_abi_version(void)
{
    return MZT_AUDIO_VERIFY_ABI_VERSION;
}

MZT_AUDIO_VERIFY_EXPORT MztAudioVerifyResult mzt_audio_verify_probe_fd(
    const MztAudioVerifyRequest *request,
    char *error_buf,
    size_t error_buf_size)
{
    if (error_buf && error_buf_size > 0)
        error_buf[0] = '\0';

    if (!request) {
        writeError(error_buf, error_buf_size, "Null audio verify request");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    if (request->abi_version != MZT_AUDIO_VERIFY_ABI_VERSION) {
        writeError(error_buf, error_buf_size, "Audio verify ABI version mismatch");
        return MZT_AUDIO_INCONCLUSIVE;
    }

    const int fd = request->fd;
    const char *filenameHint = request->filename_hint;
    const std::uint64_t maxBytesRead = request->max_bytes_read;
    const int maxAudioPackets = request->max_audio_packets;

    if (maxAudioPackets <= 0) {
        writeError(error_buf, error_buf_size, "Audio packet budget is non-positive");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    if (fd < 0) {
        writeError(error_buf, error_buf_size, "Invalid file descriptor");
        return MZT_AUDIO_UNDECODABLE;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        if (errno == EIO || errno == ESTALE || errno == ENOMEM || errno == EAGAIN) {
            writeError(error_buf, error_buf_size, "Transient stat failure on audio file descriptor");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        writeError(error_buf, error_buf_size, "File descriptor stat failed");
        return MZT_AUDIO_UNDECODABLE;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0) {
        writeError(error_buf, error_buf_size, "Target is not a non-empty regular file");
        return MZT_AUDIO_UNDECODABLE;
    }

    const auto fileSize = static_cast<std::int64_t>(st.st_size);
    FdAudioIoState ioState;
    ioState.fd = fd;
    ioState.physicalSize = fileSize;
    ioState.maxBytesRead = maxBytesRead;

    // Skip valid prepended ID3v2 tags in O(1) so large embedded APIC artwork
    // does not force sequential reading before reaching the audio stream.
    std::int64_t pos = 0;
    for (int tagCount = 0; tagCount < 8 && pos + 10 <= fileSize; ++tagCount) {
        std::uint8_t hdr[10]{};
        int ioErr = 0;
        const ssize_t got = preadAt(fd, hdr, sizeof(hdr), pos, ioErr);
        if (got < 0) {
            writeError(error_buf, error_buf_size, "I/O error while reading ID3v2 header");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        if (got < 10)
            break;
        if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3')
            break;
        const std::uint8_t verMajor = hdr[3];
        const std::uint8_t verMinor = hdr[4];
        const std::uint8_t flags = hdr[5];
        if (verMajor < 2 || verMajor > 4 || verMinor == 0xffu)
            break;
        if ((hdr[6] | hdr[7] | hdr[8] | hdr[9]) >= 0x80u)
            break;
        const std::int64_t bodyLen = (static_cast<std::int64_t>(hdr[6]) << 21)
            | (static_cast<std::int64_t>(hdr[7]) << 14)
            | (static_cast<std::int64_t>(hdr[8]) << 7)
            | static_cast<std::int64_t>(hdr[9]);
        const std::int64_t footerLen = (verMajor == 4 && (flags & 0x10u) != 0) ? 10 : 0;
        const std::int64_t totalLen = 10 + bodyLen + footerLen;
        if (totalLen <= 0 || pos > fileSize - totalLen)
            break;
        pos += totalLen;
    }
    if (pos >= fileSize) {
        writeError(error_buf, error_buf_size, "No audio data after ID3v2 tags");
        return MZT_AUDIO_UNDECODABLE;
    }

    // For raw FLAC streams, walk only the 4-byte metadata block headers and
    // present STREAMINFO directly ahead of the raw audio frames, bypassing
    // arbitrarily large PICTURE, PADDING, or comment blocks in O(blocks) I/O.
    bool synthesizedFlacHeader = false;
    if (fileSize - pos >= 42) {
        std::uint8_t magic[4]{};
        int ioErr = 0;
        const ssize_t got = preadAt(fd, magic, sizeof(magic), pos, ioErr);
        if (got < 0) {
            writeError(error_buf, error_buf_size, "I/O error while reading stream signature");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        if (got == 4 && magic[0] == 'f' && magic[1] == 'L' && magic[2] == 'a' && magic[3] == 'C') {
            std::int64_t blockPos = pos + 4;
            std::array<std::uint8_t, 42> streamInfoHeader{};
            bool haveStreamInfo = false;
            bool validChain = false;
            for (int blockIdx = 0; blockIdx < 4096 && blockPos + 4 <= fileSize; ++blockIdx) {
                std::uint8_t bh[4]{};
                const ssize_t bhGot = preadAt(fd, bh, sizeof(bh), blockPos, ioErr);
                if (bhGot < 0) {
                    writeError(error_buf, error_buf_size, "I/O error while reading FLAC metadata header");
                    return MZT_AUDIO_INCONCLUSIVE;
                }
                if (bhGot < 4)
                    break;
                const bool isLast = (bh[0] & 0x80u) != 0;
                const std::uint8_t blockType = bh[0] & 0x7fu;
                const std::int64_t blockLen = (static_cast<std::int64_t>(bh[1]) << 16)
                    | (static_cast<std::int64_t>(bh[2]) << 8)
                    | static_cast<std::int64_t>(bh[3]);
                if (blockType == 127u || blockPos + 4 > fileSize - blockLen)
                    break;
                if (blockIdx == 0) {
                    if (blockType != 0u || blockLen != 34)
                        break;
                    streamInfoHeader[0] = 'f';
                    streamInfoHeader[1] = 'L';
                    streamInfoHeader[2] = 'a';
                    streamInfoHeader[3] = 'C';
                    streamInfoHeader[4] = 0x80u;
                    streamInfoHeader[5] = 0x00u;
                    streamInfoHeader[6] = 0x00u;
                    streamInfoHeader[7] = 0x22u;
                    const ssize_t siGot = preadAt(fd, streamInfoHeader.data() + 8, 34, blockPos + 4, ioErr);
                    if (siGot < 0) {
                        writeError(error_buf, error_buf_size, "I/O error while reading FLAC STREAMINFO");
                        return MZT_AUDIO_INCONCLUSIVE;
                    }
                    if (siGot != 34)
                        break;
                    haveStreamInfo = true;
                } else if (blockType == 0u) {
                    break;
                }
                blockPos += 4 + blockLen;
                if (isLast) {
                    validChain = haveStreamInfo;
                    break;
                }
            }
            if (validChain) {
                if (blockPos >= fileSize) {
                    writeError(error_buf, error_buf_size, "FLAC stream has no audio frames after metadata");
                    return MZT_AUDIO_UNDECODABLE;
                }
                // Bound the post-metadata audio window so single-frame FLAC streams
                // with large trailing padding reach parser EOF cleanly while still
                // accommodating maximum-size FLAC frames.
                constexpr std::int64_t maxFlacAudioProbeWindow = 8ll * 1024 * 1024;
                const std::int64_t audioWindow = std::min<std::int64_t>(fileSize - blockPos, maxFlacAudioProbeWindow);
                ioState.prefix = streamInfoHeader;
                ioState.prefixSize = 42;
                ioState.bodyOffset = blockPos;
                ioState.logicalSize = 42 + audioWindow;
                synthesizedFlacHeader = true;
            }
        }
    }
    if (!synthesizedFlacHeader) {
        ioState.prefixSize = 0;
        ioState.bodyOffset = pos;
        ioState.logicalSize = fileSize - pos;
    }

    static std::once_flag quietLogOnce;
    std::call_once(quietLogOnce, [] { av_log_set_level(AV_LOG_QUIET); });

    constexpr int avioBufferSize = 32768;
    auto *avioBuffer = static_cast<std::uint8_t *>(av_malloc(avioBufferSize));
    if (!avioBuffer) {
        writeError(error_buf, error_buf_size, "Failed to allocate AVIO buffer");
        return MZT_AUDIO_INCONCLUSIVE;
    }

    AVIOContext *avioCtx = avio_alloc_context(
        avioBuffer, avioBufferSize, /*write_flag=*/0, &ioState,
        &readFdAudioPacket, nullptr, &seekFdAudioPacket);
    if (!avioCtx) {
        av_free(avioBuffer);
        writeError(error_buf, error_buf_size, "Failed to allocate AVIO context");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    AVFormatContext *fmtCtx = avformat_alloc_context();
    AVCodecContext *codecCtx = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    struct AvCleanup {
        AVFrame *&frame;
        AVPacket *&packet;
        AVCodecContext *&codecCtx;
        AVFormatContext *&fmtCtx;
        AVIOContext *&avioCtx;
        ~AvCleanup()
        {
            av_frame_free(&frame);
            av_packet_free(&packet);
            avcodec_free_context(&codecCtx);
            if (fmtCtx)
                avformat_close_input(&fmtCtx);
            if (avioCtx) {
                av_freep(&avioCtx->buffer);
                avio_context_free(&avioCtx);
            }
        }
    } cleanup{frame, packet, codecCtx, fmtCtx, avioCtx};
    if (!fmtCtx) {
        writeError(error_buf, error_buf_size, "Failed to allocate AVFormat context");
        return MZT_AUDIO_INCONCLUSIVE;
    }

    fmtCtx->pb = avioCtx;
    fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
    fmtCtx->probesize = 1024 * 1024;
    fmtCtx->max_analyze_duration = 2 * AV_TIME_BASE;

    const auto classifyError = [&](int rc, std::string_view fallbackMsg) {
        if (ioState.ioError != 0) {
            writeError(error_buf, error_buf_size, "I/O error while reading audio stream");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        if (ioState.budgetExhausted) {
            writeError(error_buf, error_buf_size, "Audio probe byte budget exhausted");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        if (rc == AVERROR(ENOMEM)) {
            writeError(error_buf, error_buf_size, "Out of memory during audio probe");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        writeError(error_buf, error_buf_size, fallbackMsg);
        return MZT_AUDIO_UNDECODABLE;
    };

    const char *hint = (filenameHint && filenameHint[0] != '\0') ? filenameHint : nullptr;
    const int openRc = avformat_open_input(&fmtCtx, hint, nullptr, nullptr);
    if (openRc < 0)
        return classifyError(openRc, "Could not open audio container");

    // Discard attached pictures and known non-audio streams before probing
    // stream info so embedded artwork is not decoded during header analysis.
    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        AVStream *s = fmtCtx->streams[i];
        if (!s)
            continue;
        const bool attachedPic = (s->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
        const bool nonAudio = s->codecpar
            && s->codecpar->codec_type != AVMEDIA_TYPE_AUDIO
            && s->codecpar->codec_type != AVMEDIA_TYPE_UNKNOWN;
        if (attachedPic || nonAudio)
            s->discard = AVDISCARD_ALL;
    }

    const int infoRc = avformat_find_stream_info(fmtCtx, nullptr);
    if (infoRc < 0)
        return classifyError(infoRc, "Could not inspect audio stream info");

    const AVCodec *decoder = nullptr;
    const int streamIndex = av_find_best_stream(fmtCtx, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (streamIndex == AVERROR_DECODER_NOT_FOUND) {
        writeError(error_buf, error_buf_size, "Audio decoder not available");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    if (streamIndex < 0 || !decoder)
        return classifyError(streamIndex, "No audio stream found");

    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        if (i != static_cast<unsigned int>(streamIndex) && fmtCtx->streams[i])
            fmtCtx->streams[i]->discard = AVDISCARD_ALL;
    }

    const AVStream *stream = fmtCtx->streams[streamIndex];
    if (!stream || !stream->codecpar
        || stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO
        || stream->codecpar->sample_rate <= 0
        || stream->codecpar->ch_layout.nb_channels <= 0)
        return classifyError(0, "Audio stream parameters invalid");

    codecCtx = avcodec_alloc_context3(decoder);
    if (!codecCtx) {
        writeError(error_buf, error_buf_size, "Failed to allocate AVCodec context");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    const int paramRc = avcodec_parameters_to_context(codecCtx, stream->codecpar);
    if (paramRc < 0)
        return classifyError(paramRc, "Could not copy audio codec parameters");
    codecCtx->thread_count = 1;
    const int codecRc = avcodec_open2(codecCtx, decoder, nullptr);
    if (codecRc < 0)
        return classifyError(codecRc, "Could not open audio decoder");

    packet = av_packet_alloc();
    frame = av_frame_alloc();
    if (!packet || !frame) {
        writeError(error_buf, error_buf_size, "Failed to allocate AVPacket or AVFrame");
        return MZT_AUDIO_INCONCLUSIVE;
    }

    const auto drainAudioFrame = [&](bool &oom) -> bool {
        for (;;) {
            const int recv = avcodec_receive_frame(codecCtx, frame);
            if (recv == 0) {
                const bool valid = frame->nb_samples > 0
                    && frame->sample_rate > 0
                    && frame->ch_layout.nb_channels > 0;
                av_frame_unref(frame);
                if (valid)
                    return true;
                continue;
            }
            if (recv == AVERROR(ENOMEM))
                oom = true;
            break;
        }
        return false;
    };

    const int maxReadPackets = maxAudioPackets > (std::numeric_limits<int>::max() / 4)
        ? std::numeric_limits<int>::max()
        : std::max(4096, maxAudioPackets * 4);
    int readPackets = 0;
    int audioPackets = 0;
    int lastReadRc = 0;
    bool reachedEof = false;
    bool drainOom = false;
    while (readPackets < maxReadPackets && audioPackets < maxAudioPackets) {
        lastReadRc = av_read_frame(fmtCtx, packet);
        if (lastReadRc < 0) {
            if (lastReadRc == AVERROR_EOF)
                reachedEof = true;
            break;
        }
        ++readPackets;
        if (packet->stream_index != streamIndex) {
            av_packet_unref(packet);
            continue;
        }
        ++audioPackets;
        const int sendRc = avcodec_send_packet(codecCtx, packet);
        av_packet_unref(packet);
        if (sendRc == AVERROR(ENOMEM)) {
            writeError(error_buf, error_buf_size, "Out of memory while sending audio packet");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        if (sendRc == 0 && drainAudioFrame(drainOom))
            return MZT_AUDIO_DECODABLE;
        if (drainOom) {
            writeError(error_buf, error_buf_size, "Out of memory while receiving audio frame");
            return MZT_AUDIO_INCONCLUSIVE;
        }
    }
    if (audioPackets > 0) {
        const int flushRc = avcodec_send_packet(codecCtx, nullptr);
        if (flushRc == AVERROR(ENOMEM)) {
            writeError(error_buf, error_buf_size, "Out of memory while flushing audio decoder");
            return MZT_AUDIO_INCONCLUSIVE;
        }
        if (flushRc == 0 && drainAudioFrame(drainOom))
            return MZT_AUDIO_DECODABLE;
        if (drainOom) {
            writeError(error_buf, error_buf_size, "Out of memory while draining flushed audio frame");
            return MZT_AUDIO_INCONCLUSIVE;
        }
    }
    if (ioState.ioError != 0 || ioState.budgetExhausted || lastReadRc == AVERROR(ENOMEM)) {
        writeError(error_buf, error_buf_size,
            ioState.budgetExhausted ? "Audio probe byte budget exhausted" : "I/O or memory error during packet read");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    if (!reachedEof && lastReadRc == 0) {
        writeError(error_buf, error_buf_size, "Audio packet budget exhausted before decodable frame");
        return MZT_AUDIO_INCONCLUSIVE;
    }
    writeError(error_buf, error_buf_size, "No decodable audio frames");
    return MZT_AUDIO_UNDECODABLE;
}

} // extern "C"
