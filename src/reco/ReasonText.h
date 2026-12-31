#pragma once

#include "reco/TrackScorer.h"

#include <cstdint>
#include <string>
#include <vector>

namespace ReasonText {

// What was true of a song when Radio picked it. The components say which of
// these mattered. A fact that is unknown stays at its default and is not named.
struct Facts {
    int plays = -1;                    // -1 = unknown
    std::int64_t daysSincePlayed = -1; // -1 = unknown
    int rating0To100 = -1;             // -1 = unrated
    bool ownRating = false;            // set by the listener, not read from the file
    std::string sharedGenre;           // the rarest genre shared with the context
    std::string soundsLikeTitle;       // the heard song it sounds most like
    int year = 0;
};

// Names facts that a listener can check. Without facts the phrases stay general.
std::string sentence(const std::vector<TrackScorer::Component> &components, const Facts &facts);
std::string sentence(const std::vector<TrackScorer::Component> &components);
std::string breakdown(const std::vector<TrackScorer::Component> &components);

} // namespace ReasonText
