#pragma once

#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

// Lightweight grouping key: whitespace-normalized + case-folded. Shared by the
// scrobbler backfill match index and the radio recommender so artist/album
// identity folds identically everywhere (deliberately distinct from the search
// engine's heavier CJK-aware Fold, which is tuned for recall, not equality).
namespace FoldKey {

// Case-fold + collapse whitespace for a single field.
inline std::string fold(std::string_view value)
{
    return muzaiten::native::caseFold(muzaiten::native::simplified(value));
}

// Composite "albumartist\nalbum" key; the newline separator can never occur in a
// simplified field, so distinct pairs never collide.
inline std::string albumKey(std::string_view albumArtist, std::string_view album)
{
    return fold(albumArtist) + '\n' + fold(album);
}

inline std::string songKey(std::string_view mbRecordingId, std::string_view artist, std::string_view title)
{
    if (!mbRecordingId.empty()) {
        return "mbid:" + std::string(mbRecordingId);
    }
    return "at:" + fold(artist) + '\n' + fold(title);
}

inline std::string albumGroupKey(std::string_view releaseGroupMbid, std::string_view albumArtist,
                                 std::string_view album)
{
    if (!releaseGroupMbid.empty()) {
        return "rg:" + std::string(releaseGroupMbid);
    }
    return albumKey(albumArtist, album);
}

// Splits a multi-artist credit into individual case-folded artist tokens on
// semicolons and featured-artist connectors ("feat.", "ft.", "featuring",
// "with") while preserving single-artist band names containing "&" or ",".
inline std::vector<std::string> artistTokens(std::string_view artistName)
{
    const std::string folded = fold(artistName);
    if (folded.empty()) {
        return {};
    }

    std::vector<std::string> tokens;
    const auto addToken = [&tokens](std::string part) {
        part = muzaiten::native::trimUnicode(part);
        while (!part.empty() && (part.front() == '(' || part.front() == '[')) {
            part.erase(part.begin());
            part = muzaiten::native::trimUnicode(part);
        }
        while (!part.empty() && (part.back() == ')' || part.back() == ']')) {
            part.pop_back();
            part = muzaiten::native::trimUnicode(part);
        }
        if (!part.empty() && std::find(tokens.begin(), tokens.end(), part) == tokens.end()) {
            tokens.push_back(std::move(part));
        }
    };

    const auto replaceAll = [](std::string &str, std::string_view from, std::string_view to) {
        std::size_t pos = 0;
        while ((pos = str.find(from, pos)) != std::string::npos) {
            str.replace(pos, from.size(), to);
            pos += to.size();
        }
    };

    const auto splitOnConnectors = [&](std::string_view segment) {
        static constexpr std::array<std::string_view, 6> kConnectors{{
            " featuring ",
            " feat. ",
            " feat ",
            " ft. ",
            " ft ",
            " with ",
        }};
        // Normalize parenthesized "(feat. X)" / "[ft. X]" into space-delimited connectors.
        std::string normalized(segment);
        replaceAll(normalized, " (feat. ", " feat. ");
        replaceAll(normalized, " (feat ", " feat ");
        replaceAll(normalized, " (ft. ", " ft. ");
        replaceAll(normalized, " (ft ", " ft ");
        replaceAll(normalized, " (featuring ", " featuring ");
        replaceAll(normalized, " [feat. ", " feat. ");
        replaceAll(normalized, " [ft. ", " ft. ");

        std::vector<std::string> pending{std::move(normalized)};
        for (const std::string_view conn : kConnectors) {
            std::vector<std::string> next;
            for (const std::string &item : pending) {
                std::size_t start = 0;
                for (;;) {
                    const std::size_t pos = item.find(conn, start);
                    if (pos == std::string::npos) {
                        next.push_back(item.substr(start));
                        break;
                    }
                    next.push_back(item.substr(start, pos - start));
                    start = pos + conn.size();
                }
            }
            pending = std::move(next);
        }
        for (std::string &part : pending) {
            addToken(std::move(part));
        }
    };

    const auto semiParts = muzaiten::native::split(folded, ';', false);
    for (const std::string_view segment : semiParts) {
        splitOnConnectors(segment);
    }
    return tokens;
}

// True when any folded artist token of `artistOrFolded` matches an entry in
// `recentTokens` (which may contain either full folded names or tokens).
inline bool artistsOverlap(std::string_view artistOrFolded, const std::unordered_set<std::string> &recentTokens)
{
    if (artistOrFolded.empty() || recentTokens.empty()) {
        return false;
    }
    const std::string folded = fold(artistOrFolded);
    if (recentTokens.contains(folded)) {
        return true;
    }
    const auto tokens = artistTokens(folded);
    for (const std::string &token : tokens) {
        if (recentTokens.contains(token)) {
            return true;
        }
    }
    return false;
}

} // namespace FoldKey
