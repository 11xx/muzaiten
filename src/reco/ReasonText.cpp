#include "reco/ReasonText.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace {

// Below this magnitude, the scorer contribution reads as noise in a tooltip.
constexpr double kExplainThreshold = 0.15;
constexpr std::size_t kMaxPositivePhrases = 3;
constexpr std::size_t kMaxNegativePhrases = 2;
constexpr std::string_view kSeparator = " \xC2\xB7 ";

std::string phraseFor(std::string_view name)
{
    if (name == "genre") {
        return "matches the session's mood";
    }
    if (name == "era") {
        return "from a similar era";
    }
    if (name == "tempo") {
        return "matches the pace";
    }
    if (name == "energy") {
        return "similar energy";
    }
    if (name == "audio") {
        return "sounds similar";
    }
    if (name == "rating") {
        return "you rate it highly";
    }
    if (name == "history") {
        return "a longtime favorite";
    }
    if (name == "novelty") {
        return "a fresh discovery";
    }
    if (name == "recency") {
        return "heard recently";
    }
    if (name == "skips") {
        return "often skipped early";
    }
    if (name == "same-artist") {
        return "artist just played";
    }
    return std::string(name);
}

// Tempo and energy count from the middle of the pool, so either can hold a song back.
std::string negativePhraseFor(std::string_view name)
{
    if (name == "tempo") {
        return "a different pace";
    }
    if (name == "energy") {
        return "different energy";
    }
    return phraseFor(name);
}

std::vector<TrackScorer::Component> sortedByMagnitude(std::vector<TrackScorer::Component> components)
{
    std::sort(components.begin(), components.end(), [](const auto &left, const auto &right) {
        return std::abs(left.value) > std::abs(right.value);
    });
    return components;
}

std::string joinWith(const std::vector<std::string> &parts, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out.append(sep);
        }
        out.append(parts[i]);
    }
    return out;
}

} // namespace

namespace ReasonText {

std::string sentence(const std::vector<TrackScorer::Component> &components)
{
    std::vector<std::string> positiveParts;
    std::vector<std::string> negativeParts;
    std::string tasteSeed;

    for (const TrackScorer::Component &component : sortedByMagnitude(components)) {
        if (component.name.starts_with("taste seed: ")) {
            tasteSeed = component.name;
            continue;
        }
        if (std::abs(component.value) < kExplainThreshold) {
            continue;
        }
        if (component.value > 0.0) {
            if (positiveParts.size() < kMaxPositivePhrases) {
                positiveParts.push_back(phraseFor(component.name));
            }
        } else if (negativeParts.size() < kMaxNegativePhrases) {
            negativeParts.push_back(negativePhraseFor(component.name));
        }
    }

    if (!tasteSeed.empty()) {
        positiveParts.insert(positiveParts.begin(), std::move(tasteSeed));
    }

    if (positiveParts.empty() && negativeParts.empty()) {
        return {};
    }
    if (positiveParts.empty()) {
        return "Radio pick (held back): " + joinWith(negativeParts, kSeparator);
    }

    std::string result = "Radio pick: " + joinWith(positiveParts, kSeparator);
    if (!negativeParts.empty()) {
        result += " (held back: " + joinWith(negativeParts, kSeparator) + ")";
    }
    return result;
}

std::string breakdown(const std::vector<TrackScorer::Component> &components)
{
    std::vector<std::string> parts;
    const std::vector<TrackScorer::Component> sorted = sortedByMagnitude(components);
    parts.reserve(sorted.size());
    for (const TrackScorer::Component &component : sorted) {
        const double rounded = std::round(component.value * 10.0) / 10.0;
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%s%.1f", rounded >= 0.0 ? "+" : "-", std::abs(rounded));
        parts.push_back(component.name + " " + buf);
    }
    return joinWith(parts, kSeparator);
}

} // namespace ReasonText
