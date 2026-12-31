#include "reco/ReasonText.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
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

std::string count(std::int64_t number, std::string_view one, std::string_view many)
{
    return std::to_string(number) + " " + std::string(number == 1 ? one : many);
}

// Titles and tags can be of any length, and a reason is one line.
std::string shortened(const std::string &text)
{
    constexpr std::size_t kMaxBytes = 60;
    if (text.size() <= kMaxBytes) {
        return text;
    }
    std::size_t end = kMaxBytes;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
        --end; // not inside a UTF-8 character
    }
    return text.substr(0, end) + "\xE2\x80\xA6";
}

std::string playsPhrase(int plays)
{
    if (plays == 0) {
        return "no plays on record";
    }
    return plays == 1 ? "played once" : "played " + std::to_string(plays) + " times";
}

std::string agoPhrase(std::int64_t days)
{
    if (days == 0) {
        return "played today";
    }
    if (days < 60) {
        return "played " + count(days, "day", "days") + " ago";
    }
    return days < 730 ? "last played " + std::to_string(days / 30) + " months ago"
                      : "last played " + std::to_string(days / 365) + " years ago";
}

std::string starsPhrase(int rating0To100, bool own)
{
    // Half stars are the finest step the player offers.
    const int halves = (rating0To100 + 5) / 10;
    std::string stars = std::to_string(halves / 2) + (halves % 2 == 1 ? ".5" : "");
    stars += halves == 2 ? " star" : " stars";
    return own ? "you gave it " + stars : "rated " + stars + " in its file";
}

// A phrase the listener can check, or the general one when the fact is unknown.
std::string phraseFor(std::string_view name, const ReasonText::Facts &facts)
{
    if (name == "genre" && !facts.sharedGenre.empty()) {
        return "also tagged " + shortened(facts.sharedGenre);
    }
    if (name == "audio" && !facts.soundsLikeTitle.empty()) {
        return "sounds like \xE2\x80\x9C" + shortened(facts.soundsLikeTitle) + "\xE2\x80\x9D";
    }
    if (name == "era" && facts.year > 0) {
        return "from a similar time (" + std::to_string(facts.year) + ")";
    }
    if (name == "rating" && facts.rating0To100 >= 0) {
        return starsPhrase(facts.rating0To100, facts.ownRating);
    }
    if ((name == "history" || name == "novelty") && facts.plays >= 0) {
        return playsPhrase(facts.plays);
    }
    if (name == "recency" && facts.daysSincePlayed >= 0) {
        return agoPhrase(facts.daysSincePlayed);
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
    return sentence(components, {});
}

std::string sentence(const std::vector<TrackScorer::Component> &components, const Facts &facts)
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
            // History and novelty can both speak for a song, with the same fact.
            std::string phrase = phraseFor(component.name, facts);
            if (positiveParts.size() < kMaxPositivePhrases && !std::ranges::contains(positiveParts, phrase)) {
                positiveParts.push_back(std::move(phrase));
            }
        } else if (negativeParts.size() < kMaxNegativePhrases) {
            negativeParts.push_back(phraseFor(component.name, facts));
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
