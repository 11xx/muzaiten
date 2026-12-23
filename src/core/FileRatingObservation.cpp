#include "core/FileRatingObservation.h"

#include "native/Utf8.h"

#include <algorithm>
#include <expected>
#include <string_view>

namespace muzaiten {
namespace {

using State = FileRatingObservation::State;

bool asciiDigits(std::string_view text)
{
    return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

int digit(char c) { return c - '0'; }

std::optional<int> integer(std::string_view text, int ceiling)
{
    if (!asciiDigits(text))
        return {};
    int value = 0;
    for (char c : text) {
        value = value * 10 + digit(c);
        if (value > ceiling)
            return {};
    }
    return value;
}

std::expected<int, State> parse(std::string_view text, bool fmps)
{
    text = native::trim(text);
    if (!fmps) {
        if (const auto value = integer(text, 100))
            return *value;
        return std::unexpected(State::Invalid);
    }
    const std::size_t dot = text.find('.');
    const auto whole = integer(dot == std::string_view::npos ? text : text.substr(0, dot), 1);
    if (!whole)
        return std::unexpected(State::Invalid);
    if (dot == std::string_view::npos)
        return *whole * 100;
    const std::string_view fraction = text.substr(dot + 1);
    if (!asciiDigits(fraction))
        return std::unexpected(State::Invalid);
    const auto nonzero = [](char c) { return c != '0'; };
    if (*whole == 1 && std::ranges::any_of(fraction, nonzero))
        return std::unexpected(State::Invalid);
    if (fraction.size() > 2 && std::ranges::any_of(fraction.substr(2), nonzero))
        return std::unexpected(State::Unsupported);
    return *whole * 100 + 10 * digit(fraction.front()) + (fraction.size() > 1 ? digit(fraction[1]) : 0);
}

std::optional<std::vector<std::string>> field(
    const std::map<std::string, std::vector<std::string>> &tags, const std::string &key)
{
    const auto entry = tags.find(key);
    return entry == tags.end() ? std::nullopt : std::optional(entry->second);
}

}

FileRatingObservation observeFileRating(const MetadataBlob::FullMetadata &metadata)
{
    FileRatingFields fields{field(metadata.tags, "RATING"),
        field(metadata.tags, "FMPS_RATING")};
    if (!metadata.rawRatingFields)
        return {std::move(fields), State::Unsupported, {}};
    if (metadata.ratingStream ? !metadata.ratingWholeStreamFile : metadata.codec == "opus")
        return {std::move(fields), State::Scoped, {}, metadata.ratingStream};
    auto observed = observeRatingFields(std::move(fields));
    observed.stream = metadata.ratingStream;
    return observed;
}

FileRatingObservation observeRatingFields(FileRatingFields fields)
{
    std::optional<int> exact;
    bool conflict = false, invalid = false, unsupported = false;
    const auto read = [&](const std::optional<std::vector<std::string>> &values, bool fmps) {
        if (!values)
            return;
        invalid |= values->empty();
        for (const auto &raw : *values) {
            const auto parsed = parse(raw, fmps);
            if (!parsed) {
                invalid |= parsed.error() == State::Invalid;
                unsupported |= parsed.error() == State::Unsupported;
            } else {
                conflict |= exact && *exact != *parsed;
                exact = *parsed;
            }
        }
    };
    read(fields.rating, false);
    read(fields.fmps, true);
    if (conflict)
        return {std::move(fields), State::Ambiguous, {}};
    if (invalid)
        return {std::move(fields), State::Invalid, {}};
    if (unsupported)
        return {std::move(fields), State::Unsupported, {}};
    return {std::move(fields), exact ? State::Exact : State::Missing, exact};
}

}
