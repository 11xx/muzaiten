#include "search/ResultRanker.h"

#include "core/MusicSort.h"
#include "core/Track.h"
#include "native/Utf8.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <unordered_set>

namespace Search {

namespace {

bool isLosslessCodec(std::string_view codec)
{
    static const std::unordered_set<std::string> kLossless = {
        "flac", "alac", "wav", "aiff", "aif", "ape",
        "wv",   "tak",  "dsf", "dff",  "tta", "shn",
    };
    return kLossless.contains(muzaiten::native::toLowerAscii(codec));
}

Track toTrack(const SearchRecord &r)
{
    Track t;
    t.title            = r.title;
    t.artistName       = r.artistName;
    t.albumArtistName  = r.albumArtistName;
    t.albumTitle       = r.albumTitle;
    t.date             = r.date;
    t.originalDate     = r.date;
    t.trackNumber      = r.trackNumber;
    t.discNumber       = r.discNumber;
    t.durationMs       = r.durationMs;
    t.effectiveRating0To100 = r.rating0To100;
    t.fileMtime        = r.fileMtime;
    t.fileSize         = r.fileSize;
    t.filename         = r.filename;
    return t;
}

int cmpInt(std::int64_t a, std::int64_t b)
{
    return a < b ? -1 : (a > b ? 1 : 0);
}

} // namespace

int audioQualityScore(const SearchRecord &rec)
{
    int s = 0;
    if (isLosslessCodec(rec.codec)) s += 4'000'000;
    s += rec.bitDepth * 100'000;
    s += rec.sampleRateHz / 100;
    s += rec.bitrateKbps;
    s += rec.channels * 50;
    return s;
}

void ResultRanker::sort(std::vector<ScoredResult> &results) const
{
    if (results.size() < 2) return;

    std::vector<RankRule> rules;
    for (const RankRule &r : m_config.rules) {
        if (r.enabled) rules.push_back(r);
    }
    if (rules.empty()) return;

    const bool needTrack = std::any_of(rules.begin(), rules.end(), [](const RankRule &r) {
        return r.kind == RankKind::LibraryOrder || r.kind == RankKind::MusicField;
    });
    const bool needQuality = std::any_of(rules.begin(), rules.end(), [](const RankRule &r) {
        return r.kind == RankKind::AudioQuality;
    });

    const std::size_t n = results.size();
    std::vector<Track> tracks;
    std::vector<int> quality;
    if (needTrack) {
        tracks.resize(n);
        for (std::size_t i = 0; i < n; ++i) tracks[i] = toTrack(results[i].rec);
    }
    if (needQuality) {
        quality.resize(n);
        for (std::size_t i = 0; i < n; ++i) quality[i] = audioQualityScore(results[i].rec);
    }

    std::vector<std::string> foldedPrefixes(rules.size());
    for (std::size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].kind == RankKind::PreferredDirectory && !rules[i].param.empty()) {
            std::string prefix = Fold::foldText(rules[i].param); // a path norm starts with its primary fold
            while (prefix.size() > 1 && prefix.back() == '/') {
                prefix.pop_back();
            }
            foldedPrefixes[i] = std::move(prefix);
        }
    }

    const auto matchesDirectory = [](std::string_view normPath, std::string_view prefix) -> bool {
        if (prefix.empty() || !normPath.starts_with(prefix)) return false;
        if (prefix == "/") return true;
        return normPath.size() == prefix.size() || normPath[prefix.size()] == '/';
    };

    auto ruleCmp = [&](std::size_t ruleIdx, std::size_t a, std::size_t b) -> int {
        const RankRule &rule = rules[ruleIdx];
        const bool desc = rule.dir == MusicSort::SortDirection::Descending;
        switch (rule.kind) {
        case RankKind::Relevance: {
            int raw = cmpInt(results[a].score, results[b].score);
            return desc ? -raw : raw;
        }
        case RankKind::AudioQuality: {
            int raw = cmpInt(quality[a], quality[b]);
            return desc ? -raw : raw;
        }
        case RankKind::PreferredDirectory: {
            const std::string &p = foldedPrefixes[ruleIdx];
            const int ha = matchesDirectory(results[a].rec.normPath, p) ? 1 : 0;
            const int hb = matchesDirectory(results[b].rec.normPath, p) ? 1 : 0;
            int raw = cmpInt(ha, hb);
            return desc ? -raw : raw;
        }
        case RankKind::MusicField: {
            int raw = MusicSort::compareField(rule.field, tracks[a], tracks[b]);
            return desc ? -raw : raw;
        }
        case RankKind::LibraryOrder: {
            int raw = MusicSort::compareField(rule.field, tracks[a], tracks[b]);
            if (desc) raw = -raw;
            if (raw != 0) return raw;
            for (MusicSort::SortField f : MusicSort::tiebreakChainFor(rule.field)) {
                int t = MusicSort::compareField(f, tracks[a], tracks[b]);
                if (t != 0) return t;
            }
            return 0;
        }
        }
        return 0;
    };

    std::vector<std::size_t> order(n);
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        for (std::size_t i = 0; i < rules.size(); ++i) {
            const int c = ruleCmp(i, a, b);
            if (c != 0) return c < 0;
        }
        return false;
    });

    std::vector<ScoredResult> reordered;
    reordered.reserve(n);
    for (std::size_t idx : order) reordered.push_back(std::move(results[idx]));
    results = std::move(reordered);
}

} // namespace Search
