#pragma once

#include "core/FileRatingObservation.h"
#include "core/ScanFile.h"

#include <expected>
#include <optional>
#include <string>
#include <variant>

namespace muzaiten::scanner {

struct SetFileRating { int value; };
struct ClearFileRating {};
struct RestoreFileRating { FileRatingFields fields; };
using FileRatingEdit = std::variant<SetFileRating, ClearFileRating, RestoreFileRating>;

struct FileRatingMirrorFailure {
    enum class Code {
        InvalidEdit, StaleSource, UnsupportedLayout, MalformedContainer, ResourceLimit, Io,
        StageUnavailable, WrongOutput, RatingMismatch, PreservationMismatch
    } code;
    std::optional<FileRatingFields> realized = {};
};

struct RatingFileBytes {
    std::string whole, nonRatingHeader, tail;
};

struct VerifiedRatingFile {
    std::string nativePath;
    ScanReadWitness witness;
    FileRatingFields fields;
    RatingFileBytes bytes;
};

class RatingMirrorSource {
public:
    const VerifiedRatingFile &file() const { return verified; }

private:
    explicit RatingMirrorSource(VerifiedRatingFile file) : verified(std::move(file)) {}
    VerifiedRatingFile verified;
    friend std::expected<RatingMirrorSource, FileRatingMirrorFailure> captureRatingMirrorSource(
        const std::string &, const ScanReadWitness &, const MetadataBlob::FullMetadata &);
};

struct PreparedRatingMirror {
    enum class Status { AlreadyMatching, VerifiedStage } status;
    VerifiedRatingFile file;
    FileRatingFields intended;
};

// These synchronous operations are for a file worker. The complete capture
// and native witness must describe the same selected file. Full stream
// reads are confined to the explicitly selected source and any stage.
[[nodiscard]] std::expected<RatingMirrorSource, FileRatingMirrorFailure> captureRatingMirrorSource(
    const std::string &nativePath, const ScanReadWitness &witness, const MetadataBlob::FullMetadata &capture);

[[nodiscard]] std::expected<FileRatingFields, FileRatingMirrorFailure> projectFileRating(
    const FileRatingFields &before, const FileRatingEdit &edit);

// stagePath must be an unused absolute name in a caller-owned staging
// directory with the same suffix as the source. On success the caller owns
// the stage. An already matching source returns its own evidence.
[[nodiscard]] std::expected<PreparedRatingMirror, FileRatingMirrorFailure> prepareRatingMirror(
    const RatingMirrorSource &source, const FileRatingEdit &edit, const std::string &stagePath);

// Use the output path and witness from a prepared result to recheck the same
// stage. Its whole digest can be used to bind a receipt to the prepared bytes.
[[nodiscard]] std::expected<VerifiedRatingFile, FileRatingMirrorFailure> verifyRatingMirrorOutput(
    const RatingMirrorSource &source, const FileRatingEdit &edit,
    const std::string &outputPath, const ScanReadWitness &outputWitness);

}
