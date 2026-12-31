#include "FuzzTarget.h"

#include "mpd/MpdConfig.h"
#include "playback/PlaybackProfileJson.h"
#include "reco/RadioProfileExchange.h"
#include "reco/TasteProfile.h"
#include "scrobble/BackfillParse.h"

// The first byte picks the reader. A file one of these accepts must also
// survive being exported and imported again.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    if (size == 0) return 0;
    const auto input = fuzz::text(data + 1, size - 1);
    std::string error;
    switch (data[0] % 6) {
    case 0: {
        RadioProfile profile;
        if (!RadioProfileExchange::parse(input, &profile, &error)) return 0;
        std::string first, second;
        if (!RadioProfileExchange::encode(profile, true, &first, &error)) return 0;
        RadioProfile again;
        fuzz::require(RadioProfileExchange::parse(first, &again, &error), "an exported Radio profile imports");
        fuzz::require(RadioProfileExchange::encode(again, true, &second, &error), "it exports again");
        fuzz::require(first == second, "a Radio profile is stable");
        break;
    }
    case 1: {
        TasteProfile profile;
        if (!TasteProfiles::parse(input, &profile, &error)) return 0;
        std::string first;
        if (!TasteProfiles::encode(profile, &first, &error)) return 0;
        TasteProfile again;
        fuzz::require(TasteProfiles::parse(first, &again, &error), "an exported taste profile imports");
        break;
    }
    case 2: static_cast<void>(MpdConfigParser::parseText(input)); break;
    case 3: {
        const auto first = playbackProfileToJson(playbackProfileFromJson(input));
        fuzz::require(playbackProfileToJson(playbackProfileFromJson(first)) == first, "an audio profile is stable");
        break;
    }
    case 4: static_cast<void>(BackfillParse::parseListenBrainzPage(input)); break;
    case 5: static_cast<void>(BackfillParse::parseLastFmTopTracks(input)); break;
    }
    return 0;
}
