#include "core/FileRatingObservation.h"

#include <QStringView>
#include <algorithm>

namespace muzaiten {
namespace {

using State = FileRatingObservation::State;

bool asciiDigits(QStringView text)
{
    return !text.empty() && std::ranges::all_of(text, [](QChar c) { return c >= u'0' && c <= u'9'; });
}

int digit(QChar c) { return c.unicode() - u'0'; }

std::optional<int> integer(QStringView text, int ceiling)
{
    if (!asciiDigits(text))
        return {};
    int value = 0;
    for (auto c : text) {
        value = value * 10 + digit(c);
        if (value > ceiling)
            return {};
    }
    return value;
}

std::expected<int, State> parse(QStringView text, bool fmps)
{
    text = text.trimmed();
    if (!fmps) {
        if (const auto value = integer(text, 100))
            return *value;
        return std::unexpected(State::Invalid);
    }
    const auto dot = text.indexOf(u'.');
    const auto whole = integer(dot < 0 ? text : text.first(dot), 1);
    if (!whole)
        return std::unexpected(State::Invalid);
    if (dot < 0)
        return *whole * 100;
    const auto fraction = text.sliced(dot + 1);
    if (!asciiDigits(fraction))
        return std::unexpected(State::Invalid);
    const auto nonzero = [](QChar c) { return c != u'0'; };
    if (*whole == 1 && std::ranges::any_of(fraction, nonzero))
        return std::unexpected(State::Invalid);
    if (fraction.size() > 2 && std::ranges::any_of(fraction.sliced(2), nonzero))
        return std::unexpected(State::Unsupported);
    return *whole * 100 + 10 * digit(fraction.front()) + (fraction.size() > 1 ? digit(fraction[1]) : 0);
}

std::optional<QStringList> field(const QMap<QString, QStringList> &tags, const QString &key)
{
    const auto entry = tags.constFind(key);
    return entry == tags.cend() ? std::nullopt : std::optional(entry.value());
}

}

FileRatingObservation observeFileRating(const MetadataBlob::FullMetadata &metadata)
{
    FileRatingFields fields{field(metadata.tags, QStringLiteral("RATING")),
        field(metadata.tags, QStringLiteral("FMPS_RATING"))};
    if (!metadata.rawRatingFields)
        return {std::move(fields), State::Unsupported, {}};
    if (metadata.ratingStream ? !metadata.ratingWholeStreamFile : metadata.codec == QStringLiteral("opus"))
        return {std::move(fields), State::Scoped, {}, metadata.ratingStream};
    auto observed = observeRatingFields(std::move(fields));
    observed.stream = metadata.ratingStream;
    return observed;
}

FileRatingObservation observeRatingFields(FileRatingFields fields)
{
    std::optional<int> exact;
    bool conflict = false, invalid = false, unsupported = false;
    const auto read = [&](const std::optional<QStringList> &values, bool fmps) {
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
