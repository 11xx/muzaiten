#include "core/TrackJson.h"

#include "native/Json.h"

namespace TrackJson {

muzaiten::native::Json portable(const Track &track)
{
    muzaiten::native::Json keys = muzaiten::native::Json::object();
    const auto put = [&](std::string_view key, const std::string &value) {
        if (!value.empty()) keys[std::string(key)] = value;
    };
    put("occurrence_id", track.queueOccurrenceId);
    if (track.localFile) put("file_id", track.localFile->id);
    if (track.localCatalogue) {
        const auto &identity = *track.localCatalogue;
        put("recording_id", identity.recording);
        put("canonical_recording_id", identity.canonicalRecording);
        put("release_id", identity.release);
        put("slot_id", identity.slot);
    }
    return keys;
}

} // namespace TrackJson
