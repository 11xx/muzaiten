#include "playback/GstPlaybackAnalysis.h"
#include "indexer/Fft.h"

#include <gst/audio/audio.h>
#include <gst/gst.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <type_traits>

namespace {

using Analysis = PlaybackBackend::AudioAnalysis;
using FftPlan = Fft::RealFft2048;
constexpr int kFftSize = FftPlan::kSize;
constexpr int kMaxChannels = 8;
constexpr int kFramesPerSecond = 30;
constexpr int kBands = std::tuple_size_v<decltype(Analysis::bands)>;
constexpr std::int64_t kLease = GST_SECOND;
constexpr std::int64_t kMaxAge = 180 * GST_MSECOND;
constexpr gsize kMaxBufferBytes = 4 * 1024 * 1024;

std::int64_t nowNs()
{
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

struct GstPlaybackAnalysis::Analyzer {
    // The producer owns the FFT workspace and all PCM. The reader consumes
    // only small aggregate frames, scheduled at their sink running times.
    struct Frame {
        Analysis value;
        std::uint64_t generation = 0;
        std::int64_t due = 0;
    };
    std::array<Frame, 48> frames{};
    std::atomic<size_t> head{0};
    std::atomic<size_t> tail{0};
    Frame latest;

    Analysis read(std::uint64_t epoch, std::int64_t now)
    {
        auto pos = tail.load(std::memory_order_relaxed);
        const auto end = head.load(std::memory_order_acquire);
        while (pos != end) {
            const auto &frame = frames[pos];
            if (frame.generation > epoch) break;
            if (frame.generation == epoch) {
                if (frame.due > now) break;
                latest = frame;
            }
            pos = (pos + 1) % frames.size();
        }
        tail.store(pos, std::memory_order_release);
        if (latest.generation != epoch || now - latest.due > kMaxAge) return {};
        return latest.value;
    }

    GstAudioInfo format{};
    std::uint64_t generation = 0;
    std::uint64_t sequence = 0;
    int stride = 0;
    int hop = 0;
    int width = 0;
    int position = 0;
    int partial = 0;
    int measured = 0;
    std::int64_t lastEnd = 0;
    double squares = 0;
    float peak = 0;
    std::array<float, kMaxChannels> sums{};
    std::array<std::array<float, kFftSize>, kMaxChannels> samples{};
    std::array<float, kFftSize> window{};
    std::array<double, kBands + 1> edges{};
    FftPlan fft;
    FftPlan::Workspace workspace;
    std::array<float, kFftSize> input{};
    std::array<double, FftPlan::kBins> power{};

    void resetWindow()
    {
        position = partial = measured = 0;
        squares = peak = 0;
        sums.fill(0);
    }

    void configure(GstPad *pad, std::uint64_t epoch)
    {
        generation = epoch;
        width = 0;
        auto *caps = gst_pad_get_current_caps(pad);
        if (!caps) return;
        const bool valid = gst_caps_get_size(caps) == 1
            && gst_structure_has_name(gst_caps_get_structure(caps, 0), "audio/x-raw")
            && gst_audio_info_from_caps(&format, caps);
        gst_caps_unref(caps);
        if (!valid || !GST_AUDIO_INFO_IS_VALID(&format) || !format.finfo->unpack_func
            || (format.finfo->unpack_format != GST_AUDIO_FORMAT_S32
                && format.finfo->unpack_format != GST_AUDIO_FORMAT_F64)
            || format.layout != GST_AUDIO_LAYOUT_INTERLEAVED || format.channels > kMaxChannels
            || format.rate < 8000 || format.rate > 768000) return;

        // Average adjacent input samples at high rates. Use up to two hops
        // for the Hann window and zero-pad shorter transforms.
        stride = 1 + (format.rate - 1) / (kFftSize * kFramesPerSecond);
        hop = format.rate / (stride * kFramesPerSecond);
        width = std::min(kFftSize, 2 * hop);
        resetWindow();
        lastEnd = 0;
        for (int i = 0; i < width; ++i) {
            window[i] = static_cast<float>(0.5 - 0.5 * std::cos(2 * std::numbers::pi * i / width));
        }
        input.fill(0);
        for (int i = 0; i <= kBands; ++i) {
            const double hz = 40 * std::pow(16000.0 / 40, double(i) / kBands);
            edges[i] = hz * kFftSize * stride / format.rate;
        }
    }

    void publish(std::int64_t due)
    {
        const auto pos = head.load(std::memory_order_relaxed);
        const auto next = (pos + 1) % frames.size();
        if (next == tail.load(std::memory_order_acquire)) return;

        // Combine channel power so opposite-polarity stereo remains visible.
        std::array<double, kBands> energy{};
        for (int ch = 0; ch < format.channels; ++ch) {
            for (int i = 0; i < width; ++i) input[i] = samples[ch][i] * window[i];
            fft.forwardPower(input, power, workspace);
            for (int i = 0; i < kBands && edges[i] < kFftSize / 2; ++i) {
                const double end = std::min(edges[i + 1], kFftSize / 2.0);
                const double center = (edges[i] + end) * 0.5;
                const int bin = static_cast<int>(center);
                double strongest = std::lerp(power[bin], power[bin + 1], center - bin);
                for (int j = static_cast<int>(std::ceil(edges[i])); j < end; ++j)
                    strongest = std::max(strongest, power[j]);
                energy[i] += strongest;
            }
        }
        auto &frame = frames[pos];
        frame.due = due;
        frame.generation = generation;
        auto &value = frame.value;
        value.available = true;
        value.sequence = ++sequence;
        value.level = static_cast<float>(std::sqrt(squares / (format.channels * stride * measured)));
        value.peak = peak;
        // The coherent gain of a Hann-windowed real sine is width / 4.
        const double scale = 16.0 / (format.channels * width * width);
        for (int i = 0; i < kBands; ++i) {
            const double db = 10 * std::log10(std::max(1e-9, scale * energy[i]));
            value.bands[i] = static_cast<float>(std::clamp(1 + db / 72, 0.0, 1.0));
        }
        head.store(next, std::memory_order_release);
    }

    template<class T>
    void consume(const guint8 *data, int count, std::int64_t start)
    {
        // A starving stream can restart without a segment change. Its first
        // transform must not overlap the samples held before the stall.
        if (lastEnd && std::abs(start - lastEnd) > kMaxAge) resetWindow();
        lastEnd = start + count * GST_SECOND / format.rate;
        constexpr int chunk = 128;
        std::array<T, chunk * kMaxChannels> unpacked;
        const auto *info = format.finfo;
        for (int offset = 0; offset < count; offset += chunk) {
            const int n = std::min(count - offset, chunk);
            info->unpack_func(info, GST_AUDIO_PACK_FLAG_TRUNCATE_RANGE, unpacked.data(),
                              data + offset * format.bpf, n * format.channels);
            for (int i = 0; i < n; ++i) {
                for (int ch = 0; ch < format.channels; ++ch) {
                    const auto raw = unpacked[i * format.channels + ch];
                    float x;
                    if constexpr (std::is_integral_v<T>) x = static_cast<float>(raw) * (1.0F / 2147483648.0F);
                    else x = std::isfinite(raw) ? static_cast<float>(std::clamp(raw, -1.0, 1.0)) : 0;
                    squares += x * x;
                    peak = std::max(peak, std::abs(x));
                    sums[ch] += x;
                }
                if (++partial < stride) continue;
                for (int ch = 0; ch < format.channels; ++ch) {
                    samples[ch][position] = sums[ch] / static_cast<float>(stride);
                    sums[ch] = 0;
                }
                partial = 0;
                ++measured;
                if (++position < width) continue;
                publish(start + (offset + i + 1LL) * GST_SECOND / format.rate);
                position -= hop;
                for (int ch = 0; ch < format.channels; ++ch) {
                    auto *samplesForChannel = samples[ch].data();
                    std::memmove(samplesForChannel, samplesForChannel + hop, position * sizeof(float));
                }
                squares = peak = 0;
                measured = 0;
            }
        }
    }
};

GstPlaybackAnalysis::GstPlaybackAnalysis() = default;
GstPlaybackAnalysis::~GstPlaybackAnalysis() = default;

PlaybackBackend::AudioAnalysis GstPlaybackAnalysis::poll()
{
    const auto now = nowNs();
    if (!m_analyzer) m_analyzer = std::make_unique<Analyzer>();
    if (m_until.load(std::memory_order_relaxed) <= now) ++m_generation;
    // The first lease publishes the analyzer. Storage lives with this graph
    // until all callbacks have drained, including after the lease expires.
    m_until.store(now + kLease, std::memory_order_release);
    const auto epoch = m_generation.load();
    const auto result = m_analyzer->read(epoch, now);
    return epoch == m_generation.load() ? result : Analysis{};
}

void GstPlaybackAnalysis::suspend()
{
    m_until.store(0, std::memory_order_release);
    ++m_generation;
}

void GstPlaybackAnalysis::event(GstEvent *event)
{
    switch (GST_EVENT_TYPE(event)) {
    case GST_EVENT_STREAM_START:
    case GST_EVENT_CAPS:
    case GST_EVENT_SEGMENT:
    case GST_EVENT_GAP:
    case GST_EVENT_EOS:
        ++m_generation;
        break;
    default:
        break;
    }
}

void GstPlaybackAnalysis::observe(GstPad *pad, const GstSegment &segment, GstBuffer *buffer)
{
    auto until = m_until.load(std::memory_order_acquire);
    if (!until || !buffer) return;
    const auto now = nowNs();
    if (now >= until) {
        m_until.compare_exchange_strong(until, 0, std::memory_order_relaxed);
        return;
    }
    if (GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DISCONT)) ++m_generation;
    if (GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_GAP)
        || GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DECODE_ONLY)
        || GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_CORRUPTED)
        || segment.format != GST_FORMAT_TIME || segment.rate != 1.0 || !GST_BUFFER_PTS_IS_VALID(buffer)) {
        ++m_generation;
        return;
    }
    auto &analyzer = *m_analyzer;
    const auto epoch = m_generation.load();
    if (!m_until.load(std::memory_order_acquire)) return;
    if (analyzer.generation != epoch) analyzer.configure(pad, epoch);
    if (!analyzer.width) return;
    // The probe sees buffers before sink synchronization. Schedule each
    // window against the sink clock, including multiple hops in one buffer.
    const auto pts = gst_segment_to_running_time(&segment, GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
    if (!GST_CLOCK_TIME_IS_VALID(pts)) return;
    auto *sink = gst_pad_get_parent_element(pad);
    if (!sink) return;
    const auto running = gst_element_get_current_running_time(sink);
    gst_object_unref(sink);
    if (!GST_CLOCK_TIME_IS_VALID(running)) return;
    const auto delta = GST_CLOCK_DIFF(running, pts);
    if (delta < -kMaxAge || delta > kLease) return;
    const auto bytes = gst_buffer_get_size(buffer);
    const auto &format = analyzer.format;
    if (bytes % format.bpf || bytes / format.bpf > static_cast<gsize>(format.rate / 2)
        || bytes > kMaxBufferBytes) {
        ++m_generation;
        return;
    }
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return;
    const auto count = static_cast<int>(bytes / format.bpf);
    if (format.finfo->unpack_format == GST_AUDIO_FORMAT_S32)
        analyzer.consume<gint32>(map.data, count, now + delta);
    else
        analyzer.consume<double>(map.data, count, now + delta);
    gst_buffer_unmap(buffer, &map);
}
