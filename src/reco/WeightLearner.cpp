#include "reco/WeightLearner.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

double clampedExp(double value)
{
    return std::exp(std::clamp(value, -40.0, 40.0));
}

double sigmoid(double value)
{
    if (value >= 0.0) {
        const double z = std::exp(-value);
        return 1.0 / (1.0 + z);
    }
    const double z = std::exp(value);
    return z / (1.0 + z);
}

double sampleWeight(const WeightLearner::Sample &sample)
{
    return std::isfinite(sample.weight) ? std::max(0.0, sample.weight) : 0.0;
}

double finiteFeature(const WeightLearner::Sample &sample, const std::string &componentName)
{
    const auto it = sample.features.find(componentName);
    const double value = it != sample.features.end() ? it->second : 0.0;
    return std::isfinite(value) ? value : 0.0;
}

double clampedMultiplier(double coefficient, double defaultWeight)
{
    if (defaultWeight == 0.0) {
        return 1.0;
    }
    // exp(-coefficient) for rewards AND penalties: a positive coefficient
    // means the component's recorded contribution raised skip probability.
    // For a reward that discredits the component (shrink). For a penalty the
    // coefficient is driven by NEGATIVE feature values, so predicting skips
    // shows up as a negative coefficient: the penalty warned and was
    // ignored, so it grows in magnitude; a positive coefficient means the
    // un-penalized tracks were the ones skipped and the penalty shrinks.
    return std::clamp(clampedExp(-coefficient), 0.25, 4.0);
}

void setComponentWeight(TrackScorer::Weights &weights, std::string_view componentName, double value)
{
    if (componentName == "genre") {
        weights.genreWeight = value;
    } else if (componentName == "era") {
        weights.eraWeight = value;
    } else if (componentName == "tempo") {
        weights.tempoWeight = value;
    } else if (componentName == "energy") {
        weights.energyWeight = value;
    } else if (componentName == "audio") {
        weights.audioWeight = value;
    } else if (componentName == "rating") {
        weights.ratingWeight = value;
    } else if (componentName == "history") {
        weights.historyWeight = value;
    } else if (componentName == "novelty") {
        weights.noveltyWeight = value;
    } else if (componentName == "recency") {
        weights.recencyPenalty = value;
    } else if (componentName == "skips") {
        weights.skipPenalty = value;
    } else if (componentName == "same-artist") {
        weights.sameArtistPenalty = value;
    }
}

constexpr std::size_t kHeldOutGroups = 5;

struct Row {
    std::vector<double> features;
    double weight = 0.0;
    double label = 0.0;
};

struct Fit {
    double intercept = 0.0;
    std::vector<double> coefficients;
    double base = 0.0; // log odds of a skip without looking at the features
};

double logOdds(const Fit &fit, const Row &row)
{
    double z = fit.intercept;
    for (std::size_t i = 0; i < row.features.size(); ++i) {
        z += fit.coefficients[i] * row.features[i];
    }
    return z;
}

// Weighted logistic regression: every per-sample term (the error, the class
// balance behind the intercept, and the normalizer) is scaled by the sample's
// weight, so a sample at weight w counts exactly like w copies of a full
// sample. Rows of the group `leftOut` do not take part.
bool fitRows(const std::vector<Row> &rows, const WeightLearner::Options &options, std::size_t leftOut, Fit &fit)
{
    std::vector<const Row *> used;
    double positive = 0.0;
    double negative = 0.0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i % kHeldOutGroups != leftOut) {
            used.push_back(&rows[i]);
            (rows[i].label > 0.0 ? positive : negative) += rows[i].weight;
        }
    }
    const double n = positive + negative;
    if (n <= 0.0) {
        return false;
    }
    fit.intercept = std::log(std::max(1e-6, positive) / std::max(1.0, negative));
    fit.base = fit.intercept;
    fit.coefficients.assign(rows.front().features.size(), 0.0);

    std::vector<double> gradients(fit.coefficients.size(), 0.0);
    for (int iteration = 0; iteration < options.iterations; ++iteration) {
        std::fill(gradients.begin(), gradients.end(), 0.0);
        double interceptGradient = 0.0;
        for (const Row *row : used) {
            const double error = row->weight * (sigmoid(logOdds(fit, *row)) - row->label);
            interceptGradient += error;
            for (std::size_t i = 0; i < gradients.size(); ++i) {
                gradients[i] += error * row->features[i];
            }
        }
        fit.intercept -= options.learningRate * interceptGradient / n;
        for (std::size_t i = 0; i < gradients.size(); ++i) {
            const double regularized = gradients[i] / n + (options.l2Lambda * fit.coefficients[i]) / n;
            fit.coefficients[i] -= options.learningRate * regularized;
        }
    }
    return true;
}

double logLoss(double z, double label)
{
    return -std::log(std::clamp(label > 0.0 ? sigmoid(z) : sigmoid(-z), 1e-12, 1.0));
}

// Every pick is predicted once by a fit that has not seen it.
void measureHeldOut(const std::vector<Row> &rows, const WeightLearner::Options &options, WeightLearner::Result &result)
{
    std::vector<std::pair<double, double>> gains; // gain and weight
    double total = 0.0;
    double weights = 0.0;
    for (std::size_t group = 0; group < kHeldOutGroups; ++group) {
        Fit fit;
        if (!fitRows(rows, options, group, fit)) {
            return;
        }
        for (std::size_t i = group; i < rows.size(); i += kHeldOutGroups) {
            const double gain = logLoss(fit.base, rows[i].label) - logLoss(logOdds(fit, rows[i]), rows[i].label);
            gains.emplace_back(gain, rows[i].weight);
            total += gain * rows[i].weight;
            weights += rows[i].weight;
        }
    }
    if (weights <= 0.0) {
        return;
    }
    result.heldOutGain = total / weights;
    double squares = 0.0;
    for (const auto &[gain, weight] : gains) {
        const double delta = weight * (gain - result.heldOutGain);
        squares += delta * delta;
    }
    result.heldOutError = std::sqrt(squares) / weights;
}

} // namespace

namespace WeightLearner {

std::vector<ComponentSpec> componentSpecs()
{
    const TrackScorer::Weights defaults = TrackScorer::defaultWeights();
    return {
        {"genre", "genreWeight", defaults.genreWeight},
        {"era", "eraWeight", defaults.eraWeight},
        {"tempo", "tempoWeight", defaults.tempoWeight},
        {"energy", "energyWeight", defaults.energyWeight},
        {"audio", "audioWeight", defaults.audioWeight},
        {"rating", "ratingWeight", defaults.ratingWeight},
        {"history", "historyWeight", defaults.historyWeight},
        {"novelty", "noveltyWeight", defaults.noveltyWeight},
        {"recency", "recencyPenalty", defaults.recencyPenalty},
        {"skips", "skipPenalty", defaults.skipPenalty},
        {"same-artist", "sameArtistPenalty", defaults.sameArtistPenalty},
    };
}

bool componentWeight(const TrackScorer::Weights &weights, std::string_view componentName, double *weight)
{
    double value = 0.0;
    if (componentName == "genre") {
        value = weights.genreWeight;
    } else if (componentName == "era") {
        value = weights.eraWeight;
    } else if (componentName == "tempo") {
        value = weights.tempoWeight;
    } else if (componentName == "energy") {
        value = weights.energyWeight;
    } else if (componentName == "audio") {
        value = weights.audioWeight;
    } else if (componentName == "rating") {
        value = weights.ratingWeight;
    } else if (componentName == "history") {
        value = weights.historyWeight;
    } else if (componentName == "novelty") {
        value = weights.noveltyWeight;
    } else if (componentName == "recency") {
        value = weights.recencyPenalty;
    } else if (componentName == "skips") {
        value = weights.skipPenalty;
    } else if (componentName == "same-artist") {
        value = weights.sameArtistPenalty;
    } else {
        return false;
    }
    if (weight != nullptr) {
        *weight = value;
    }
    return true;
}

Result learn(const std::vector<Sample> &samples, Options options)
{
    Result result;
    result.sampleCount = static_cast<int>(samples.size());
    for (const Sample &sample : samples) {
        if (sample.earlySkip) {
            ++result.positiveLabels;
        }
    }

    options.minSamples = std::max(1, options.minSamples);
    options.minPositiveLabels = std::max(1, options.minPositiveLabels);
    options.iterations = std::max(1, options.iterations);
    options.learningRate = std::max(0.0001, options.learningRate);
    options.l2Lambda = std::max(0.0, options.l2Lambda);

    if (result.sampleCount < options.minSamples) {
        result.error = "not enough listening data yet (have " + std::to_string(result.sampleCount)
            + ", need " + std::to_string(options.minSamples) + ")";
        return result;
    }
    if (result.positiveLabels < options.minPositiveLabels) {
        result.error = "not enough early-skip listening data yet (have " + std::to_string(result.positiveLabels)
            + ", need " + std::to_string(options.minPositiveLabels) + ")";
        return result;
    }

    const std::vector<ComponentSpec> specs = componentSpecs();
    std::vector<int> nonZeroSamples(specs.size(), 0);
    std::vector<Row> rows;
    rows.reserve(samples.size());
    for (const Sample &sample : samples) {
        Row row{{}, sampleWeight(sample), sample.earlySkip ? 1.0 : 0.0};
        row.features.reserve(specs.size());
        for (const ComponentSpec &spec : specs) {
            row.features.push_back(finiteFeature(sample, spec.componentName));
        }
        rows.push_back(std::move(row));
    }

    Fit fit;
    if (!fitRows(rows, options, kHeldOutGroups, fit)) {
        result.error = "listening data carries no weight";
        return result;
    }
    const std::vector<double> &coefficients = fit.coefficients;
    if (options.requireEvidence) {
        measureHeldOut(rows, options, result);
        if (result.heldOutGain <= result.heldOutError) {
            result.error = "your skips do not follow a pattern that Radio's weights can use yet (have "
                + std::to_string(result.sampleCount) + " picks, more may show one)";
            return result;
        }
    }

    result.suggestedWeights = TrackScorer::defaultWeights();
    result.components.reserve(specs.size());
    for (std::size_t i = 0; i < specs.size(); ++i) {
        for (const Sample &sample : samples) {
            if (finiteFeature(sample, specs[i].componentName) != 0.0) {
                ++nonZeroSamples[i];
            }
        }

        const double multiplier = clampedMultiplier(coefficients[i], specs[i].defaultWeight);
        const double suggested = specs[i].defaultWeight * multiplier;
        setComponentWeight(result.suggestedWeights, specs[i].componentName, suggested);
        result.components.push_back({
            specs[i].componentName,
            specs[i].weightKey,
            coefficients[i],
            multiplier,
            specs[i].defaultWeight,
            suggested,
            nonZeroSamples[i],
        });
    }

    result.suggestedWeightsJson = TrackScorer::weightsToJson(result.suggestedWeights);
    result.ok = true;
    return result;
}

} // namespace WeightLearner
