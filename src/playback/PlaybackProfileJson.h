#pragma once

#include "playback/PlaybackTypes.h"

#include <string>
#include <string_view>

// The saved form of a PlaybackProfile (the playback.profile setting). Fields
// missing from older saves take their defaults or, for the cross-mode memory,
// the active mode's values.
PlaybackProfile playbackProfileFromJson(std::string_view json);
std::string playbackProfileToJson(const PlaybackProfile &profile);
// The ReplayGain mode and pre-amp are kept as settings of their own. A value
// that is missing or not valid leaves the profile as it is.
void applyReplayGainSettings(PlaybackProfile &profile, std::string_view mode, std::string_view preampDb);
