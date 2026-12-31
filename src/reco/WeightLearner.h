#pragma once

#include "reco/TrackScorer.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace WeightLearner {

struct ComponentSpec {
    std::string componentName;
    std::string weightKey;
    double defaultWeight = 0.0;
};

// One labeled radio pick. `weight` scales how much the label counts in the
// fit: 1.0 is a full observation, smaller values carry less evidence (a
// rejection inferred without a play), 0.0 leaves the fit untouched. Sample
// and positive-label thresholds count samples regardless of weight.
struct Sample {
    std::unordered_map<std::string, double> features;
    bool earlySkip = false;
    double weight = 1.0;
};

struct Options {
    int minSamples = 200;
    int minPositiveLabels = 20;
    int iterations = 1200;
    double learningRate = 0.5;
    double l2Lambda = 1.0;
    // Refuse a suggestion that cannot predict picks it was not fitted to.
    bool requireEvidence = true;
};

struct ComponentResult {
    std::string componentName;
    std::string weightKey;
    double coefficient = 0.0;
    double multiplier = 1.0;
    double defaultWeight = 0.0;
    double suggestedWeight = 0.0;
    int nonZeroSamples = 0;
};

struct Result {
    bool ok = false;
    std::string error;
    int sampleCount = 0;
    int positiveLabels = 0;
    // How much better the fit predicts picks that were left out of it than the
    // plain skip rate does, in nats per pick, and the standard error of that.
    double heldOutGain = 0.0;
    double heldOutError = 0.0;
    std::vector<ComponentResult> components;
    TrackScorer::Weights suggestedWeights;
    std::string suggestedWeightsJson;
};

std::vector<ComponentSpec> componentSpecs();
bool componentWeight(const TrackScorer::Weights &weights, std::string_view componentName, double *weight);
Result learn(const std::vector<Sample> &samples, Options options = {});

} // namespace WeightLearner
