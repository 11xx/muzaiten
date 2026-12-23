#include "playlist/PlaylistMatcher.h"

#include "native/Utf8.h"
#include "search/SearchQuery.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace PlaylistMatcher {

namespace {

using PlaylistImport::ImportEntry;
using PlaylistImport::normalizeForMatch;
using PlaylistImport::stripTitleNoise;
using Search::ScoredResult;
using Search::SearchIndex;
using Search::SearchQuery;

// Words too generic to help in the relaxed free-text fallback.
bool isStopWord(std::string_view word)
{
    static constexpr std::array<std::string_view, 9> kStop = {
        "the", "a", "an", "of", "and", "to", "in", "de", "la",
    };
    return std::ranges::find(kStop, word) != kStop.end();
}

// Words that join or decorate an artist credit without naming anyone in it.
// Symbols such as "&", "+" and "/" fall away as token separators.
bool isJoinWord(std::string_view word)
{
    static constexpr std::array<std::string_view, 7> kJoin = {
        "and", "feat", "ft", "featuring", "vs", "x", "the",
    };
    return std::ranges::find(kJoin, word) != kJoin.end();
}

// Identifying tokens of a folded artist credit: split at anything that is not a
// letter or digit, drop join words. A credit made only of join words keeps them,
// since a band called "The The" or "X" is still a name.
std::unordered_set<std::string> artistTokens(std::string_view folded)
{
    std::unordered_set<std::string> all;
    std::unordered_set<std::string> named;
    std::string token;
    const auto flush = [&] {
        if (token.empty()) {
            return;
        }
        all.insert(token);
        if (!isJoinWord(token)) {
            named.insert(token);
        }
        token.clear();
    };
    std::size_t pos = 0;
    while (pos < folded.size()) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(folded, pos, cp);
        if (muzaiten::native::isUnicodeLetterOrNumber(cp)) {
            token.append(folded.data() + pos, step);
        } else {
            flush();
        }
        pos += step;
    }
    flush();
    return named.empty() ? all : named;
}

// artistCreditsAgree on credits already folded like the index's norm fields.
bool foldedCreditsAgree(std::string_view foldedCredit, std::string_view foldedOther)
{
    const std::unordered_set<std::string> a = artistTokens(foldedCredit);
    const std::unordered_set<std::string> b = artistTokens(foldedOther);
    if (a.empty() || b.empty()) {
        return false;
    }
    const auto &smaller = a.size() <= b.size() ? a : b;
    const auto &larger = a.size() <= b.size() ? b : a;
    for (const std::string &token : smaller) {
        if (!larger.contains(token)) {
            return false;
        }
    }
    return true;
}

// A title:"..." phrase clause for the entry's title, or empty when there is no
// title. With `stripNoise`, packaging tags are removed; without it the FULL title
// is used so a real version discriminator ("(Full Mix)", "(Instrumental)") still
// distinguishes copies. Quote the raw value and let SearchQuery::parse fold it
// with the SAME Fold the index uses, folding both sides identically. (Do NOT
// pre-run normalizeForMatch: it turns punctuation into spaces, so "Static-X"
// would become "static x" and no longer phrase-match the index's "static-x".)
std::string titleClause(const ImportEntry &entry, bool stripNoise)
{
    const std::string title = muzaiten::native::simplified(stripNoise ? stripTitleNoise(entry.title) : entry.title);
    if (title.empty()) {
        return {};
    }
    return "title:" + Search::quoteFieldValue(title);
}

// Build a scoped query that matches the artist and title as whole PHRASES
// (quoted field values), e.g. artist:"suni clay" title:"my hood". Phrase matching
// is far more precise than AND-ing each word separately, which scatter-matched
// unrelated tracks and produced spurious MultiMatch. The relaxed per-word fallback
// (relaxedQueryString) still provides recall when a phrase is too strict.
std::string scopedQueryString(const ImportEntry &entry, bool stripNoise)
{
    std::string out;
    const std::string artist = muzaiten::native::simplified(entry.artist);
    if (!artist.empty()) {
        out = "artist:" + Search::quoteFieldValue(artist);
    }
    const std::string title = titleClause(entry, stripNoise);
    if (!title.empty()) {
        if (!out.empty()) {
            out.push_back(' ');
        }
        out += title;
    }
    return out;
}

// The full title first so a version discriminator like "(Full Mix)" still picks
// the right copy, then the noise-stripped title to shed packaging junk. Empty
// clauses are left out; a duplicate (nothing to strip) is listed once.
std::vector<std::string> queryVariants(const ImportEntry &entry,
                                       std::string (*build)(const ImportEntry &, bool))
{
    std::vector<std::string> variants;
    for (const bool stripNoise : {false, true}) {
        std::string query = build(entry, stripNoise);
        if (!query.empty() && std::ranges::find(variants, query) == variants.end()) {
            variants.push_back(std::move(query));
        }
    }
    return variants;
}

// Relaxed fallback: every word as a free term across the whole haystack.
std::string relaxedQueryString(const ImportEntry &entry)
{
    const std::string combined = normalizeForMatch(
        entry.artist + " " + stripTitleNoise(entry.title));
    std::vector<std::string_view> words = muzaiten::native::split(combined, ' ', /*keepEmpty=*/false);
    words.erase(std::remove_if(words.begin(), words.end(), isStopWord), words.end());
    if (words.size() > 8) {
        words.resize(8);
    }
    std::string joined;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i > 0) {
            joined.push_back(' ');
        }
        joined.append(words[i]);
    }
    return joined;
}

std::vector<ScoredResult> run(const SearchIndex &index, const std::string &queryString, bool fuzzy)
{
    if (muzaiten::native::trimUnicode(queryString).empty()) {
        return {};
    }
    return index.match(SearchQuery::parse(queryString), fuzzy);
}

// Path lookups go through the engine too: a single exact path: term.
std::vector<ScoredResult> matchByPath(const SearchIndex &index, const std::string &needle,
                                      bool filenameOnly)
{
    if (needle.empty()) {
        return {};
    }
    SearchQuery query;
    Search::Term term;
    term.kind = filenameOnly ? Search::TermKind::FilenameText : Search::TermKind::PathText;
    term.text = muzaiten::native::toLowerUnicode(needle);
    term.rawText = needle;
    term.forceExact = true;
    query.terms.push_back(std::move(term));
    return index.match(query, /*fuzzyMode=*/false);
}

// How a result list was found: its base confidence and which guards apply.
struct Tier {
    int confidence;   // base confidence for a hit found this way
    bool fuzzy;       // fuzzy hits pass the magnet guard; exact-substring hits are trusted
    bool titleOnly;   // the query addressed the title alone, so coverage judges the title alone
};

Tier scopedTier(bool fuzzy)
{
    return {fuzzy ? kConfidenceScopedFuzzy : kConfidenceScopedExact, fuzzy, /*titleOnly=*/false};
}

Tier titleAnchoredTier(bool fuzzy)
{
    return {fuzzy ? kConfidenceTitleAnchoredFuzzy : kConfidenceTitleAnchoredExact, fuzzy,
            /*titleOnly=*/true};
}

constexpr Tier kRelaxedTier{kConfidenceRelaxed, /*fuzzy=*/true, /*titleOnly=*/false};

// Fraction of the candidate's queried-field length the query plausibly explains.
// Used to reject fuzzy "magnet" candidates whose long fields dwarf a short query.
// Only the fields the query addressed count: a title-only query is judged against
// the title, so a long artist credit that was verified separately cannot sink it.
double coverageRatio(const ScoredResult &hit, const ImportEntry &entry, bool titleOnly)
{
    const std::string queryText = titleOnly
        ? stripTitleNoise(entry.title)
        : entry.artist + " " + stripTitleNoise(entry.title);
    std::string querySignal = normalizeForMatch(queryText);
    querySignal.erase(std::remove(querySignal.begin(), querySignal.end(), ' '), querySignal.end());
    const std::size_t queryCount = muzaiten::native::countUtf8CodePoints(querySignal);
    const std::size_t candCount = muzaiten::native::countUtf8CodePoints(hit.rec.normTitle)
        + (titleOnly ? 0 : muzaiten::native::countUtf8CodePoints(hit.rec.normArtist));
    if (queryCount == 0 || candCount == 0) {
        return 1.0;  // nothing to judge -> do not penalize
    }
    return std::min(1.0, static_cast<double>(queryCount) / static_cast<double>(candCount));
}

// True when the candidate title shares a real word with the query title: used to
// reject fuzzy/relaxed hits that matched only via the artist or scattered
// subsequence noise (e.g. "The Only" landing on "Stronger (...) Remix"). A
// significant query-title token (>= 4 chars) must appear in the candidate title.
// Titles with no significant token are not gated (nothing to anchor on).
bool titleWordOverlaps(const ScoredResult &hit, const ImportEntry &entry)
{
    if (hit.rec.normTitle.empty()) {
        return false;
    }
    const std::string normalized = normalizeForMatch(stripTitleNoise(entry.title));
    const std::vector<std::string_view> tokens = muzaiten::native::split(normalized, ' ', /*keepEmpty=*/false);
    bool hadSignificant = false;
    for (const std::string_view token : tokens) {
        if (muzaiten::native::countUtf8CodePoints(token) >= 4) {
            hadSignificant = true;
            if (hit.rec.normTitle.find(token) != std::string::npos) {
                return true;
            }
        }
    }
    return !hadSignificant;
}

// Heuristic certainty (0-100) of a single chosen hit: the tier `base` plus a
// reward for being uncontested and for album/duration corroboration.
int confidenceFor(const ScoredResult &hit, const ImportEntry &entry, int base, bool uncontested)
{
    int c = base + (uncontested ? kConfidenceUncontested : 0);
    if (!entry.album.empty() && !hit.rec.normAlbum.empty()) {
        const std::string wantedAlbum = normalizeForMatch(entry.album);
        if (!wantedAlbum.empty() && hit.rec.normAlbum.find(wantedAlbum) != std::string::npos) {
            c += kConfidenceAlbumMatch;
        }
    }
    if (entry.durationMs > 0 && std::llabs(hit.rec.durationMs - entry.durationMs) <= kDurationToleranceMs) {
        c += kConfidenceDuration;
    }
    return std::clamp(c, 0, 100);
}

// Finalize a single chosen hit: Matched when confident, else Approximate (still
// auto-picked, but flagged with the close set kept for a quick review).
Outcome single(const ScoredResult &hit, const ImportEntry &entry, int base, bool uncontested,
               const std::string &queryUsed, const std::vector<ScoredResult> &alternatives)
{
    Outcome outcome;
    outcome.best = hit.rec;
    outcome.queryUsed = queryUsed;
    outcome.confidence0To100 = confidenceFor(hit, entry, base, uncontested);
    if (outcome.confidence0To100 >= kMatchedConfidence) {
        outcome.decision = Decision::Matched;
    } else {
        outcome.decision = Decision::Approximate;
        outcome.candidatePaths.reserve(alternatives.size());
        for (const ScoredResult &r : alternatives) {
            outcome.candidatePaths.push_back(r.rec.path);
        }
    }
    return outcome;
}

// Decide from a scored result list. `tier` says how the results were found;
// `entry` supplies album/duration tiebreakers.
Outcome decide(const std::vector<ScoredResult> &results, const ImportEntry &entry,
               const std::string &queryUsed, const Tier &tier)
{
    Outcome outcome;
    outcome.queryUsed = queryUsed;
    const int base = tier.confidence;

    // Magnet guard on the fuzzy tiers: drop candidates whose queried fields dwarf
    // the query (a long field fuzzily "contains" almost any short query).
    // Exact-substring tiers are reliable and keep every hit.
    std::vector<ScoredResult> kept;
    if (tier.fuzzy) {
        for (const ScoredResult &r : results) {
            if (coverageRatio(r, entry, tier.titleOnly) >= kMinFuzzyCoverage
                && titleWordOverlaps(r, entry)) {
                kept.push_back(r);
            }
        }
    } else {
        kept = results;
    }

    if (kept.empty()) {
        return outcome;  // Pending (nothing survived, or magnets only)
    }
    if (kept.size() == 1) {
        return single(kept.front(), entry, base, /*uncontested=*/true, queryUsed, kept);
    }

    // The "close set": everything scoring near the top hit.
    const int topScore = kept.front().score;
    std::vector<ScoredResult> close;
    for (const ScoredResult &r : kept) {
        if (r.score >= static_cast<int>(topScore * kCloseScoreRatio)) {
            close.push_back(r);
        }
        if (static_cast<int>(close.size()) >= kMaxCandidates) {
            break;
        }
    }
    if (close.size() == 1) {
        return single(close.front(), entry, base, /*uncontested=*/true, queryUsed, close);
    }

    // The full close set is what a MultiMatch presents: tiebreakers below only
    // try to RESOLVE to a single hit; they must not silently drop the other valid
    // copies from the candidate list when they fail to resolve.
    const std::vector<ScoredResult> closeFull = close;

    // Tiebreakers, never filters: album text, then duration proximity. If they
    // single out exactly one of the close hits, trust it (corroborated, so not
    // "uncontested" but the album/duration bonus lifts its confidence).
    if (!entry.album.empty()) {
        const std::string wantedAlbum = normalizeForMatch(entry.album);
        std::vector<ScoredResult> albumHits;
        for (const ScoredResult &r : close) {
            if (!wantedAlbum.empty() && r.rec.normAlbum.find(wantedAlbum) != std::string::npos) {
                albumHits.push_back(r);
            }
        }
        if (albumHits.size() == 1) {
            return single(albumHits.front(), entry, base, /*uncontested=*/false, queryUsed, close);
        }
        if (!albumHits.empty()) {
            close = std::move(albumHits);
        }
    }
    if (entry.durationMs > 0) {
        std::vector<ScoredResult> durationHits;
        for (const ScoredResult &r : close) {
            if (std::llabs(r.rec.durationMs - entry.durationMs) <= kDurationToleranceMs) {
                durationHits.push_back(r);
            }
        }
        if (durationHits.size() == 1) {
            return single(durationHits.front(), entry, base, /*uncontested=*/false, queryUsed, close);
        }
        if (!durationHits.empty()) {
            close = std::move(durationHits);
        }
    }

    outcome.decision = Decision::MultiMatch;
    outcome.candidatePaths.reserve(closeFull.size());
    for (const ScoredResult &r : closeFull) {
        outcome.candidatePaths.push_back(r.rec.path);
    }
    return outcome;
}

} // namespace

bool artistCreditsAgree(const std::string &credit, const std::string &other)
{
    return foldedCreditsAgree(Search::Fold::foldText(credit), Search::Fold::foldText(other));
}

Outcome match(const SearchIndex &index, const ImportEntry &entry, bool exactOnly)
{
    // 1. Direct path resolution (m3u/csv exports). Exact full path, then
    //    basename (same files on a different machine/layout).
    if (!entry.directPath.empty()) {
        std::vector<ScoredResult> hits = matchByPath(index, entry.directPath, false);
        if (hits.size() == 1) {
            return single(hits.front(), entry, kConfidencePath, true, {}, hits);
        }
        const std::string basename = std::filesystem::path(entry.directPath).filename().string();
        hits = matchByPath(index, basename, true);
        if (hits.size() == 1) {
            return single(hits.front(), entry, kConfidencePath, true, {}, hits);
        }
    }

    // 2. Field-scoped artist:/title: phrase, full title before the noise-stripped
    //    one. Exact mode for both before fuzzy, so a precise hit always beats a
    //    loose one.
    const std::vector<std::string> scopedQueries = queryVariants(entry, scopedQueryString);
    const std::string stripped = scopedQueryString(entry, /*stripNoise=*/true);
    std::vector<bool> modes{false};
    if (!exactOnly) {
        modes.push_back(true);  // fuzzy pass only when not restricted to exact
    }
    for (const bool fuzzy : modes) {
        for (const std::string &scoped : scopedQueries) {
            const std::vector<ScoredResult> results = run(index, scoped, fuzzy);
            if (!results.empty()) {
                return decide(results, entry, scoped, scopedTier(fuzzy));
            }
        }
    }

    if (exactOnly) {
        Outcome pending;
        pending.queryUsed = !stripped.empty() ? stripped
            : (!scopedQueries.empty() ? scopedQueries.front() : std::string{});
        return pending;  // strict mode: no title-anchored, fuzzy, or relaxed guessing
    }

    // 3. Title-anchored: the title phrase alone, same variants and modes as the
    //    scoped tier, keeping only hits whose credited artist (track or album
    //    artist) agrees with the artist guess by token subset. This is where a
    //    credit written differently on each side lands: "Usher feat. Lil Jon &
    //    Ludacris" for a track tagged "Usher", "Simon and Garfunkel" for "Simon &
    //    Garfunkel". The title hit carries the confidence; agreement lifts it out
    //    of the relaxed tier and never admits a hit on its own, so an entry with
    //    no artist guess skips straight to the relaxed fallback.
    const std::string artistGuess = Search::Fold::foldText(entry.artist);
    if (!artistTokens(artistGuess).empty()) {
        const std::vector<std::string> titleQueries = queryVariants(entry, titleClause);
        for (const bool fuzzy : {false, true}) {
            for (const std::string &titleQuery : titleQueries) {
                std::vector<ScoredResult> agreeing;
                for (const ScoredResult &r : run(index, titleQuery, fuzzy)) {
                    if (foldedCreditsAgree(artistGuess, r.rec.normArtist)
                        || foldedCreditsAgree(artistGuess, r.rec.normAlbumArtist)) {
                        agreeing.push_back(r);
                    }
                }
                if (!agreeing.empty()) {
                    return decide(agreeing, entry, titleQuery, titleAnchoredTier(fuzzy));
                }
            }
        }
    }

    // 4. Relaxed free-text fallback (whole haystack, fuzzy), least certain tier.
    const std::string relaxed = relaxedQueryString(entry);
    std::vector<ScoredResult> results = run(index, relaxed, /*fuzzy=*/true);
    Outcome outcome = decide(results, entry, relaxed.empty() ? stripped : relaxed, kRelaxedTier);
    if (outcome.decision == Decision::Pending && outcome.queryUsed.empty()) {
        // Keep something re-runnable on the pending item for the edit modal.
        outcome.queryUsed = stripped.empty() ? relaxed : stripped;
    }
    return outcome;
}

} // namespace PlaylistMatcher
