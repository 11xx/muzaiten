#pragma once

#include "domain/DomainCommands.h"

#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::scanner {

struct FileCredit {
    std::string name;
    std::optional<std::string> join;
};

struct FileReleasePosition {
    unsigned medium, track;
};

struct FileSubjectIds {
    std::string subject, evidence;
};

struct FileArtistIds {
    std::string artist;
    // Required only for a slot with a scoped artist identifier observation.
    std::string evidence;
};

struct FileObservationIds {
    std::string file, origin;
    std::int64_t at = 0;
    FileSubjectIds recording;
    std::optional<FileSubjectIds> release, releaseTrack, releaseGroup, work;

    // Empty leaves the list unbound. Otherwise align each entry with its
    // prepared slot. A null entry represents an unresolved artist.
    std::vector<std::optional<FileArtistIds>> performers, albumArtists;
};

struct FileObservationError {
    enum Code {
        NotCompleted, InvalidArchive, TooLarge, MissingAssignment,
        UnexpectedAssignment, InvalidAssignment, ReusedEvidence, InvalidRecord
    } code;
    std::string_view coordinate = {};
};

class PreparedFileObservation {
public:
    struct CreditList {
        std::vector<FileCredit> credits;
        // The tag scopes this single code to a single credit slot.
        // The artist binding still comes from the host.
        std::optional<std::string> statedIdentifier;
        bool identifierTagsPresent = false;
        bool unusableNames = false;
    };

    [[nodiscard]] const CreditList &performers() const { return performerCredits; }
    [[nodiscard]] const CreditList &albumArtists() const { return albumArtistCredits; }
    [[nodiscard]] const musicdata::Value &recordingFields() const { return recording; }
    [[nodiscard]] const std::optional<musicdata::Value> &releaseFields() const { return release; }
    [[nodiscard]] const std::optional<musicdata::Value> &trackFields() const { return releaseTrack; }
    [[nodiscard]] const std::optional<musicdata::Value> &releaseGroupFields() const { return releaseGroup; }
    [[nodiscard]] const std::optional<musicdata::Value> &workFields() const { return work; }
    [[nodiscard]] const std::optional<FileReleasePosition> &releasePosition() const { return mediaPosition; }

    [[nodiscard]] std::expected<domain::AdmitCatalogue, FileObservationError>
    materialize(const FileObservationIds &ids) const;

private:
    PreparedFileObservation() = default;
    friend std::expected<PreparedFileObservation, FileObservationError> prepareFileObservation(
        const domain::FileTagCapture &);

    musicdata::Value file{musicdata::Value::Map{}};
    bool captured = false;
    std::map<std::string, std::vector<std::string>> residualTags;
    std::vector<std::string> performerFrames, albumArtistFrames;
    musicdata::Value recording{musicdata::Value::Map{}};
    std::optional<musicdata::Value> release, releaseTrack, releaseGroup, work;
    std::optional<FileReleasePosition> mediaPosition;
    CreditList performerCredits, albumArtistCredits;
};

// Call for a successful TagReader result from a completed tag batch.
// An omitted archive permits only file facts and measured duration.
[[nodiscard]] std::expected<PreparedFileObservation, FileObservationError>
prepareFileObservation(const domain::FileTagCapture &completed);

}
