#include "indexer/Dsp.h"

#include "indexer/Fft.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>
#include <optional>
#include <utility>

namespace {

constexpr std::size_t kNFft = 2'048;
constexpr std::size_t kHop = 512;
constexpr std::size_t kNMels = 128;
// Analysis needs enough audio for one autocorrelation window plus gating
// context; anything shorter reports no features rather than noise.
constexpr double kMinDurationSecs = 5.0;

constexpr double kAmin = 1e-10;
constexpr double kTopDb = 80.0;
// Frames whose total power is below this are treated as silence and skipped
// so centroid/flatness describe the audible program, not the noise floor.
constexpr double kSilentFramePower = 1e-9;

constexpr double kAcWindowSecs = 8.0;
constexpr double kStartBpm = 120.0;
constexpr double kStdBpmOctaves = 1.0;
constexpr double kMaxBpm = 320.0;
constexpr double kMinBpm = 30.0;

constexpr double kBlockSecs = 0.400;
constexpr double kBlockOverlap = 0.75;
constexpr double kAbsoluteGateLufs = -70.0;
constexpr double kRelativeGateLu = -10.0;
constexpr double kLufsOffset = -0.691;

std::vector<double> hannWindow(std::size_t n)
{
    std::vector<double> window(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double phase = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(n);
        window[i] = 0.5 - 0.5 * std::cos(phase);
    }
    return window;
}

const std::array<float, kNFft> &analysisWindow()
{
    static const std::array<float, kNFft> window = [] {
        std::array<float, kNFft> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            const double phase = 2.0 * std::numbers::pi * static_cast<double>(i) /
                                 static_cast<double>(values.size());
            values[i] = static_cast<float>(0.5 - 0.5 * std::cos(phase));
        }
        return values;
    }();
    return window;
}

void powerFrame2048(const float *source,
                    std::array<float, kNFft> &windowed,
                    double *power,
                    Fft::RealFft2048::Workspace &workspace) noexcept
{
    const std::array<float, kNFft> &window = analysisWindow();
    for (std::size_t i = 0; i < kNFft; ++i) {
        windowed[i] = source[i] * window[i];
    }
    static const Fft::RealFft2048 transform;
    transform.forwardPower(windowed,
                           std::span<double, Fft::RealFft2048::kBins>(
                               power, Fft::RealFft2048::kBins),
                           workspace);
}

void reflectPadInto(const std::vector<float> &samples, std::size_t pad, std::vector<float> &out)
{
    out.clear();
    if (samples.size() < 2) {
        out.assign(samples.begin(), samples.end());
        return;
    }
    const std::size_t edge = std::min(pad, samples.size() - 1);
    out.reserve(samples.size() + 2 * edge);
    for (std::size_t i = edge; i >= 1; --i) {
        out.push_back(samples[i]);
    }
    out.insert(out.end(), samples.begin(), samples.end());
    for (std::size_t i = 0; i < edge; ++i) {
        out.push_back(samples[samples.size() - 2 - i]);
    }
}

std::vector<float> reflectPad(const std::vector<float> &samples, std::size_t pad)
{
    std::vector<float> out;
    reflectPadInto(samples, pad, out);
    return out;
}

constexpr double kMinLogHz = 1'000.0;
constexpr double kLinearSlope = 3.0 / 200.0;
constexpr double kMinLogMel = kMinLogHz * kLinearSlope;

double melLogStep()
{
    return std::log(6.4) / 27.0;
}

double hzToMel(double hz)
{
    if (hz < kMinLogHz) {
        return hz * kLinearSlope;
    }
    return kMinLogMel + std::log(hz / kMinLogHz) / melLogStep();
}

double melToHz(double mel)
{
    if (mel < kMinLogMel) {
        return mel / kLinearSlope;
    }
    return kMinLogHz * std::exp((mel - kMinLogMel) * melLogStep());
}

struct Biquad {
    double b0 = 0.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
};

// K-weighting stage 1: +3.99984 dB high shelf at 1681.97 Hz, Q 0.70718
// (De Man's spec-matched parameters).
Biquad kWeightHighShelf(double rate)
{
    const double gDb = 3.999'843'854;
    const double q = 0.707'175'237;
    const double fc = 1'681.974'451;

    const double k = std::tan(std::numbers::pi * fc / rate);
    const double vh = std::pow(10.0, gDb / 20.0);
    const double vb = std::pow(vh, 0.499'666'774);
    const double a0 = 1.0 + k / q + k * k;
    return {
        (vh + vb * k / q + k * k) / a0,
        2.0 * (k * k - vh) / a0,
        (vh - vb * k / q + k * k) / a0,
        2.0 * (k * k - 1.0) / a0,
        (1.0 - k / q + k * k) / a0,
    };
}

// K-weighting stage 2: high pass at 38.135 Hz, Q 0.50033.
Biquad kWeightHighPass(double rate)
{
    const double q = 0.500'327'037;
    const double fc = 38.135'470'88;

    const double k = std::tan(std::numbers::pi * fc / rate);
    const double a0 = 1.0 + k / q + k * k;
    return {
        1.0,
        -2.0,
        1.0,
        2.0 * (k * k - 1.0) / a0,
        (1.0 - k / q + k * k) / a0,
    };
}

// Per-sample biquad recurrence with explicit state, so the K-weighting
// cascade can stream without materializing whole-track double arrays. The
// arithmetic expression matches the historical whole-array pass exactly.
struct BiquadState {
    double x1 = 0.0;
    double x2 = 0.0;
    double y1 = 0.0;
    double y2 = 0.0;

    double step(const Biquad &f, double x0)
    {
        const double y0 = f.b0 * x0 + f.b1 * x1 + f.b2 * x2 - f.a1 * y1 - f.a2 * y2;
        x2 = x1;
        x1 = x0;
        y2 = y1;
        y1 = y0;
        return y0;
    }
};

std::vector<double> autocorrelate(const double *frame, std::size_t n)
{
    std::vector<double> ac(n, 0.0);
    for (std::size_t lag = 0; lag < n; ++lag) {
        double sum = 0.0;
        for (std::size_t i = 0; i < n - lag; ++i) {
            sum += frame[i] * frame[i + lag];
        }
        ac[lag] = sum;
    }
    return ac;
}

// energy v1: 0.6 × loudness (−35 LUFS → 0, −5 LUFS → 1) + 0.4 × onset
// density (6 onsets/s → 1). The blend is deliberately simple and lives
// behind kDspVersion so it can be retuned against a real corpus later.
double energyV1(double lufs, double onsetRateHz)
{
    const double loud = std::clamp((lufs + 35.0) / 30.0, 0.0, 1.0);
    const double onsets = std::clamp(onsetRateHz / 6.0, 0.0, 1.0);
    return 0.6 * loud + 0.4 * onsets;
}

} // namespace

namespace Dsp {

PowerSpectrogram powerSpectrogram(const std::vector<float> &samples, std::size_t nFft,
                                  std::size_t hop)
{
    const std::vector<float> padded = reflectPad(samples, nFft / 2);

    PowerSpectrogram spectrogram;
    spectrogram.nFft = nFft;
    if (nFft == kNFft) {
        std::array<float, kNFft> windowed{};
        Fft::RealFft2048::Workspace workspace;
        for (std::size_t start = 0; start + nFft <= padded.size(); start += hop) {
            std::vector<double> frame(Fft::RealFft2048::kBins);
            powerFrame2048(padded.data() + start, windowed, frame.data(), workspace);
            spectrogram.frames.push_back(std::move(frame));
        }
        return spectrogram;
    }

    // Arbitrary-size support is retained for oracle tooling only. Production
    // analysis and all in-tree consumers use the fixed real transform above.
    const std::vector<double> window = hannWindow(nFft);
    std::vector<std::complex<double>> buffer(nFft);
    for (std::size_t start = 0; start + nFft <= padded.size(); start += hop) {
        for (std::size_t i = 0; i < nFft; ++i) {
            buffer[i] = {static_cast<double>(padded[start + i]) * window[i], 0.0};
        }
        Fft::complexRadix2Reference(buffer);
        std::vector<double> frame(nFft / 2 + 1);
        for (std::size_t k = 0; k <= nFft / 2; ++k) {
            frame[k] = std::norm(buffer[k]);
        }
        spectrogram.frames.push_back(std::move(frame));
    }
    return spectrogram;
}

MelBank MelBank::slaney(std::size_t nMels, std::size_t nFft, double sampleRate)
{
    const std::size_t nBins = nFft / 2 + 1;
    const double fmax = sampleRate / 2.0;

    std::vector<double> melPoints(nMels + 2);
    const double melMin = hzToMel(0.0);
    const double melMax = hzToMel(fmax);
    for (std::size_t i = 0; i < melPoints.size(); ++i) {
        const double mel =
            melMin + (melMax - melMin) * static_cast<double>(i) / static_cast<double>(nMels + 1);
        melPoints[i] = melToHz(mel);
    }

    MelBank bank;
    bank.weights.assign(nMels, std::vector<double>(nBins, 0.0));
    bank.sparseSpans.reserve(nMels);
    for (std::size_t m = 0; m < nMels; ++m) {
        const double lower = melPoints[m];
        const double center = melPoints[m + 1];
        const double upper = melPoints[m + 2];
        // Slaney area normalization keeps per-filter energy comparable.
        const double enorm = 2.0 / (upper - lower);
        for (std::size_t k = 0; k < nBins; ++k) {
            const double freq = static_cast<double>(k) * sampleRate / static_cast<double>(nFft);
            const double rising = (freq - lower) / (center - lower);
            const double falling = (upper - freq) / (upper - center);
            bank.weights[m][k] = std::max(0.0, std::min(rising, falling)) * enorm;
        }
        std::size_t begin = 0;
        while (begin < nBins && bank.weights[m][begin] == 0.0) {
            ++begin;
        }
        std::size_t end = nBins;
        while (end > begin && bank.weights[m][end - 1] == 0.0) {
            --end;
        }
        const std::size_t offset = bank.sparseWeights.size();
        for (std::size_t k = begin; k < end; ++k) {
            bank.sparseWeights.push_back(bank.weights[m][k]);
        }
        bank.sparseSpans.push_back({begin, end, offset});
    }
    return bank;
}

std::vector<double> MelBank::apply(const std::vector<double> &powerFrame) const
{
    std::vector<double> out(weights.size(), 0.0);
    applyInto(powerFrame, out.data());
    return out;
}

void MelBank::applyInto(const std::vector<double> &powerFrame, double *out) const
{
    if (sparseSpans.size() == weights.size()) {
        for (std::size_t m = 0; m < sparseSpans.size(); ++m) {
            const SparseSpan &span = sparseSpans[m];
            double sum = 0.0;
            const std::size_t end = std::min(span.end, powerFrame.size());
            for (std::size_t k = span.begin; k < end; ++k) {
                sum += sparseWeights[span.offset + (k - span.begin)] * powerFrame[k];
            }
            out[m] = sum;
        }
        return;
    }
    for (std::size_t m = 0; m < weights.size(); ++m) {
        double sum = 0.0;
        const std::vector<double> &filter = weights[m];
        for (std::size_t k = 0; k < filter.size() && k < powerFrame.size(); ++k) {
            sum += filter[k] * powerFrame[k];
        }
        out[m] = sum;
    }
}

namespace {

struct AnalysisScratch {
    std::array<float, kNFft> boundaryFrame{};
    std::array<float, kNFft> windowed{};
    Fft::RealFft2048::Workspace fftWorkspace;
    std::vector<double> powerFrame;
    std::vector<double> melPowers;
};

AnalysisScratch &analysisScratch()
{
    thread_local AnalysisScratch scratch;
    return scratch;
}

// Frees an outsized mel matrix when analyze returns, on every return path.
struct ScratchTrim {
    AnalysisScratch &scratch;

    explicit ScratchTrim(AnalysisScratch &trimmed)
        : scratch(trimmed)
    {
    }
    ScratchTrim(const ScratchTrim &) = delete;
    ScratchTrim &operator=(const ScratchTrim &) = delete;

    ~ScratchTrim()
    {
        if (scratch.melPowers.capacity() * sizeof(double) > kRetainedScratchBytes) {
            std::vector<double>().swap(scratch.melPowers);
        }
    }
};

const MelBank &cachedMelBank(unsigned sampleRate)
{
    thread_local std::optional<std::pair<unsigned, MelBank>> cached;
    if (!cached || cached->first != sampleRate) {
        cached = std::make_pair(sampleRate, MelBank::slaney(kNMels, kNFft, static_cast<double>(sampleRate)));
    }
    return cached->second;
}

} // namespace

std::vector<double> onsetEnvelope(const PowerSpectrogram &spectrogram, const MelBank &melBank)
{
    std::vector<std::vector<double>> melDb;
    melDb.reserve(spectrogram.frames.size());
    double maxPower = kAmin;
    for (const std::vector<double> &frame : spectrogram.frames) {
        melDb.push_back(melBank.apply(frame));
        for (double p : melDb.back()) {
            maxPower = std::max(maxPower, p);
        }
    }
    const double floorDb = 10.0 * std::log10(maxPower) - kTopDb;
    for (std::vector<double> &frame : melDb) {
        for (double &p : frame) {
            p = std::max(10.0 * std::log10(std::max(p, kAmin)), floorDb);
        }
    }

    std::vector<double> envelope{0.0};
    for (std::size_t t = 1; t < melDb.size(); ++t) {
        double flux = 0.0;
        for (std::size_t m = 0; m < melDb[t].size(); ++m) {
            flux += std::max(melDb[t][m] - melDb[t - 1][m], 0.0);
        }
        envelope.push_back(flux / static_cast<double>(melDb[t].size()));
    }
    return envelope;
}

double onsetRate(const std::vector<double> &envelope, double frameRate)
{
    if (envelope.size() < 3 || frameRate <= 0.0) {
        return 0.0;
    }
    double globalMax = 0.0;
    for (double v : envelope) {
        globalMax = std::max(globalMax, v);
    }
    if (globalMax <= 0.0) {
        return 0.0;
    }

    const auto halfWindow = static_cast<std::size_t>(frameRate); // ~1 s of context each side
    const double delta = 0.05 * globalMax;
    std::size_t count = 0;
    for (std::size_t t = 1; t + 1 < envelope.size(); ++t) {
        if (envelope[t] <= envelope[t - 1] || envelope[t] < envelope[t + 1]) {
            continue;
        }
        const std::size_t lo = t > halfWindow ? t - halfWindow : 0;
        const std::size_t hi = std::min(t + halfWindow + 1, envelope.size());
        double localSum = 0.0;
        for (std::size_t i = lo; i < hi; ++i) {
            localSum += envelope[i];
        }
        const double localMean = localSum / static_cast<double>(hi - lo);
        if (envelope[t] > localMean + delta) {
            ++count;
        }
    }
    return static_cast<double>(count) / (static_cast<double>(envelope.size()) / frameRate);
}

std::optional<double> estimateBpm(const std::vector<double> &envelope, double frameRate)
{
    const auto window = static_cast<std::size_t>(kAcWindowSecs * frameRate);
    if (window < 8 || envelope.size() < window) {
        return std::nullopt;
    }
    if (std::ranges::all_of(envelope, [](double v) { return v <= 0.0; })) {
        return std::nullopt;
    }

    // Mean of per-window normalized autocorrelations over non-overlapping
    // windows (a windowed tempogram aggregated with mean; non-overlapping
    // windows are a documented-equivalent cheapening of the per-frame slide).
    std::vector<double> meanAc(window, 0.0);
    std::size_t windows = 0;
    for (std::size_t start = 0; start + window <= envelope.size(); start += window) {
        const std::vector<double> ac = autocorrelate(envelope.data() + start, window);
        double peak = std::numeric_limits<double>::min();
        for (double v : ac) {
            peak = std::max(peak, v);
        }
        for (std::size_t lag = 0; lag < window; ++lag) {
            meanAc[lag] += ac[lag] / peak;
        }
        ++windows;
    }
    if (windows == 0) {
        return std::nullopt;
    }
    for (double &v : meanAc) {
        v /= static_cast<double>(windows);
    }

    bool found = false;
    double bestScore = 0.0;
    double bestBpm = 0.0;
    for (std::size_t lag = 1; lag < meanAc.size(); ++lag) {
        const double bpm = 60.0 * frameRate / static_cast<double>(lag);
        if (bpm < kMinBpm || bpm >= kMaxBpm) {
            continue;
        }
        const double octaves = (std::log2(bpm) - std::log2(kStartBpm)) / kStdBpmOctaves;
        const double logPrior = -0.5 * octaves * octaves;
        // log1p compresses the autocorrelation into the prior's scale while
        // preserving peak ordering.
        const double score = std::log1p(1e6 * std::max(meanAc[lag], 0.0)) + logPrior;
        if (!found || score > bestScore) {
            found = true;
            bestScore = score;
            bestBpm = bpm;
        }
    }
    if (!found) {
        return std::nullopt;
    }
    return bestBpm;
}

Loudness gatedLoudness(std::span<const float> samples, double sampleRate)
{
    const auto blockLen = static_cast<std::size_t>(kBlockSecs * sampleRate);
    const auto step = static_cast<std::size_t>((1.0 - kBlockOverlap) * kBlockSecs * sampleRate);
    if (blockLen == 0 || step == 0 || samples.size() < blockLen) {
        return {};
    }

    // Stream the K-weighting cascade through a one-block ring instead of
    // materializing whole-track double arrays (8 bytes/sample twice over,
    // duration-scaled — the last big per-worker allocation after the
    // spectrogram went away). Each 400 ms block (BS.1770 eq. 1, mono gain
    // 1.0) still sums its own window in ascending order, so every block
    // power matches the previous whole-array formulation bit for bit; the
    // 4x overlap re-summation is retained deliberately for that reason.
    const Biquad shelf = kWeightHighShelf(sampleRate);
    const Biquad highPass = kWeightHighPass(sampleRate);
    BiquadState shelfState;
    BiquadState highPassState;
    std::vector<double> ring(blockLen, 0.0);
    std::vector<double> blockPower;
    blockPower.reserve(samples.size() / step + 1);
    std::size_t writePos = 0;         // == i % blockLen, carried
    std::size_t untilBlockEnd = blockLen; // samples left before a block completes
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double sample = std::isfinite(samples[i]) ? static_cast<double>(samples[i]) : 0.0;
        const double weighted = highPassState.step(highPass, shelfState.step(shelf, sample));
        ring[writePos] = weighted;
        if (++writePos == blockLen) {
            writePos = 0;
        }
        if (--untilBlockEnd == 0) {
            untilBlockEnd = step;
            // The block's oldest sample sits at writePos; summing the two
            // contiguous runs visits the window in ascending sample order,
            // matching the historical whole-array loop addition for
            // addition.
            double sumSq = 0.0;
            for (std::size_t slot = writePos; slot < blockLen; ++slot) {
                sumSq += ring[slot] * ring[slot];
            }
            for (std::size_t slot = 0; slot < writePos; ++slot) {
                sumSq += ring[slot] * ring[slot];
            }
            blockPower.push_back(sumSq / static_cast<double>(blockLen));
        }
    }

    std::vector<double> blockLufs;
    blockLufs.reserve(blockPower.size());
    for (double z : blockPower) {
        blockLufs.push_back(kLufsOffset
                            + 10.0 * std::log10(std::max(z, std::numeric_limits<double>::min())));
    }

    // Absolute gate at -70 LUFS (eq. 5).
    std::vector<std::size_t> absGated;
    for (std::size_t j = 0; j < blockPower.size(); ++j) {
        if (blockLufs[j] >= kAbsoluteGateLufs) {
            absGated.push_back(j);
        }
    }
    if (absGated.empty()) {
        return {};
    }

    // Relative gate 10 LU under the abs-gated mean power (eq. 6).
    double absMean = 0.0;
    for (std::size_t j : absGated) {
        absMean += blockPower[j];
    }
    absMean /= static_cast<double>(absGated.size());
    const double relativeGate = kLufsOffset + 10.0 * std::log10(absMean) + kRelativeGateLu;

    double gatedMean = 0.0;
    std::size_t gatedCount = 0;
    for (std::size_t j : absGated) {
        if (blockLufs[j] > relativeGate) {
            gatedMean += blockPower[j];
            ++gatedCount;
        }
    }
    if (gatedCount == 0) {
        return {};
    }
    gatedMean /= static_cast<double>(gatedCount);

    double meanLufs = 0.0;
    for (std::size_t j : absGated) {
        meanLufs += blockLufs[j];
    }
    meanLufs /= static_cast<double>(absGated.size());
    double variance = 0.0;
    for (std::size_t j : absGated) {
        const double d = blockLufs[j] - meanLufs;
        variance += d * d;
    }
    variance /= static_cast<double>(absGated.size());

    return {
        kLufsOffset + 10.0 * std::log10(gatedMean),
        std::sqrt(variance),
    };
}

SpectralStats spectralStats(const PowerSpectrogram &spectrogram, double sampleRate)
{
    const std::size_t bins = spectrogram.bins();
    std::vector<double> binFreqs(bins);
    for (std::size_t k = 0; k < bins; ++k) {
        binFreqs[k] = static_cast<double>(k) * sampleRate / static_cast<double>(spectrogram.nFft);
    }

    std::vector<double> centroids;
    double flatnessSum = 0.0;
    std::size_t flatnessFrames = 0;

    for (const std::vector<double> &frame : spectrogram.frames) {
        double total = 0.0;
        for (double p : frame) {
            total += p;
        }
        if (total < kSilentFramePower) {
            continue;
        }

        double weightedFreq = 0.0;
        double logSum = 0.0;
        for (std::size_t k = 0; k < frame.size(); ++k) {
            weightedFreq += frame[k] * binFreqs[k];
            logSum += std::log(std::max(frame[k], kAmin));
        }
        centroids.push_back(weightedFreq / total);

        const double logMean = logSum / static_cast<double>(frame.size());
        const double arithMean = total / static_cast<double>(frame.size());
        flatnessSum += std::exp(logMean) / std::max(arithMean, kAmin);
        ++flatnessFrames;
    }

    if (centroids.empty()) {
        return {};
    }

    double mean = 0.0;
    for (double c : centroids) {
        mean += c;
    }
    mean /= static_cast<double>(centroids.size());
    double variance = 0.0;
    for (double c : centroids) {
        variance += (c - mean) * (c - mean);
    }
    variance /= static_cast<double>(centroids.size());

    return {
        mean,
        std::sqrt(variance),
        flatnessSum / static_cast<double>(flatnessFrames),
    };
}

double zeroCrossingRate(std::span<const float> samples)
{
    if (samples.size() < 2) {
        return 0.0;
    }
    std::size_t crossings = 0;
    for (std::size_t i = 1; i < samples.size(); ++i) {
        if ((samples[i - 1] >= 0.0F) != (samples[i] >= 0.0F)) {
            ++crossings;
        }
    }
    return static_cast<double>(crossings) / static_cast<double>(samples.size() - 1);
}

std::size_t analysisBytes(std::size_t sampleCount)
{
    // One mel row per hop-spaced frame, plus about three doubles per frame
    // for the centroid list, the onset envelope and the loudness blocks.
    const std::size_t frames = sampleCount / kHop + 2;
    return frames * (kNMels + 3) * sizeof(double);
}

std::size_t retainedScratchBytes()
{
    return analysisScratch().melPowers.capacity() * sizeof(double);
}

std::optional<ScalarFeatures> analyze(std::span<const float> samples, unsigned sampleRate)
{
    const double rate = sampleRate;
    if (static_cast<double>(samples.size()) < kMinDurationSecs * rate) {
        return std::nullopt;
    }

    // Stream STFT frames instead of materializing the full linear-bin
    // spectrogram (~85 MB per 4 min and duration-scaled — the memory tax
    // that multiplied across parallel workers). Each frame feeds the
    // spectral accumulators immediately and survives only as its 128-bin
    // mel projection; the compact mel matrix must be kept whole because the
    // top_db floor needs the global mel max before dB conversion.
    //
    // The 2048-point dense helper and this streaming walk share the same
    // fixed real-FFT frame path. Power and every downstream reduction remain
    // double precision; test_dsp's field-specific v1->v2 gates pin the small
    // spectral-only change introduced by float transform arithmetic.
    //
    // Hot buffers live in thread-local scratch reused across tracks on the
    // same worker; analyze stays pure to callers. The mel matrix is one
    // flat frames×kNMels block so the walk performs no per-frame heap
    // allocation. A matrix grown past kRetainedScratchBytes is freed on
    // return, so a long track's matrix does not outlive the track.
    AnalysisScratch &scratch = analysisScratch();
    const ScratchTrim trim{scratch};

    // Reflected padding is virtual: interior frames read the caller's samples
    // directly, and only the handful of frames overlapping either reflected
    // edge are assembled into a fixed staging frame. Same values as the old
    // materialized padded copy (another 4 bytes/sample, duration-scaled)
    // without ever allocating it.
    const std::size_t edge = std::min(kNFft / 2, samples.size() - 1);
    const std::size_t paddedSize = samples.size() + 2 * edge;
    const auto reflectedSample = [&](std::size_t p) {
        if (p < edge) {
            return samples[edge - p];
        }
        if (p < edge + samples.size()) {
            return samples[p - edge];
        }
        return samples[samples.size() - 2 - (p - edge - samples.size())];
    };
    std::vector<double> binFreqs(kNFft / 2 + 1);
    for (std::size_t k = 0; k < binFreqs.size(); ++k) {
        binFreqs[k] = static_cast<double>(k) * rate / static_cast<double>(kNFft);
    }

    const MelBank &melBank = cachedMelBank(sampleRate);
    const std::size_t melFrames =
        paddedSize >= kNFft ? (paddedSize - kNFft) / kHop + 1 : 0;
    if (melFrames == 0) {
        return std::nullopt;
    }
    scratch.powerFrame.resize(kNFft / 2 + 1);
    scratch.melPowers.resize(melFrames * kNMels);
    std::vector<double> &powerFrame = scratch.powerFrame;
    std::vector<double> &melPowers = scratch.melPowers;
    std::vector<double> centroids;
    double flatnessSum = 0.0;
    std::size_t flatnessFrames = 0;
    double maxPower = kAmin;

    std::size_t frame = 0;
    for (std::size_t start = 0; start + kNFft <= paddedSize; start += kHop, ++frame) {
        const float *source = nullptr;
        if (start >= edge && start + kNFft <= edge + samples.size()) {
            source = samples.data() + (start - edge);
        } else {
            for (std::size_t i = 0; i < kNFft; ++i) {
                scratch.boundaryFrame[i] = reflectedSample(start + i);
            }
            source = scratch.boundaryFrame.data();
        }
        powerFrame2048(source, scratch.windowed,
                       powerFrame.data(), scratch.fftWorkspace);

        double total = 0.0;
        for (double p : powerFrame) {
            total += p;
        }
        if (std::isfinite(total) && total >= kSilentFramePower) {
            double weightedFreq = 0.0;
            double logSum = 0.0;
            for (std::size_t k = 0; k < powerFrame.size(); ++k) {
                weightedFreq += powerFrame[k] * binFreqs[k];
                logSum += std::log(std::max(powerFrame[k], kAmin));
            }
            centroids.push_back(weightedFreq / total);

            const double logMean = logSum / static_cast<double>(powerFrame.size());
            const double arithMean = total / static_cast<double>(powerFrame.size());
            flatnessSum += std::exp(logMean) / std::max(arithMean, kAmin);
            ++flatnessFrames;
        }

        double *melFrame = melPowers.data() + frame * kNMels;
        melBank.applyInto(powerFrame, melFrame);
        for (std::size_t m = 0; m < kNMels; ++m) {
            if (std::isfinite(melFrame[m])) {
                maxPower = std::max(maxPower, melFrame[m]);
            }
        }
    }

    const double floorDb = 10.0 * std::log10(maxPower) - kTopDb;
    for (double &p : melPowers) {
        const double finiteP = std::isfinite(p) ? p : kAmin;
        p = std::max(10.0 * std::log10(std::max(finiteP, kAmin)), floorDb);
    }
    std::vector<double> envelope{0.0};
    envelope.reserve(melFrames);
    for (std::size_t t = 1; t < melFrames; ++t) {
        const double *current = melPowers.data() + t * kNMels;
        const double *previous = current - kNMels;
        double flux = 0.0;
        for (std::size_t m = 0; m < kNMels; ++m) {
            flux += std::max(current[m] - previous[m], 0.0);
        }
        envelope.push_back(flux / static_cast<double>(kNMels));
    }
    const double frameRate = rate / static_cast<double>(kHop);

    ScalarFeatures features;
    features.tempoBpm = estimateBpm(envelope, frameRate);
    features.onsetRateHz = onsetRate(envelope, frameRate);

    const Loudness loudness = gatedLoudness(samples, rate);
    features.loudnessLufs = loudness.integratedLufs;
    features.loudnessStdDb = loudness.blockStdDb;

    if (!centroids.empty()) {
        double mean = 0.0;
        for (double c : centroids) {
            mean += c;
        }
        mean /= static_cast<double>(centroids.size());
        double variance = 0.0;
        for (double c : centroids) {
            variance += (c - mean) * (c - mean);
        }
        variance /= static_cast<double>(centroids.size());

        features.spectralCentroidMeanHz = mean;
        features.spectralCentroidStdHz = std::sqrt(variance);
        features.spectralFlatnessMean = flatnessSum / static_cast<double>(flatnessFrames);
    }
    features.zeroCrossingRate = zeroCrossingRate(samples);

    if (loudness.integratedLufs) {
        features.energy = energyV1(*loudness.integratedLufs, features.onsetRateHz);
    }
    return features;
}

} // namespace Dsp
