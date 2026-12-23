#include "core/ScanReadWitness.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "scanner/FileRatingMirror.h"
#include "scanner/TagReader.h"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include <sys/resource.h>

using namespace muzaiten;
using namespace muzaiten::scanner;
using Code = FileRatingMirrorFailure::Code;
using Clock = std::chrono::steady_clock;
using muzaiten::native::Json;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

Json fields(const FileRatingFields &raw)
{
    const auto value = [](const auto &list) -> Json {
        if (!list) return Json(nullptr);
        Json arr = Json::array();
        for (const auto &item : *list) arr.push_back(item);
        return arr;
    };
    return Json::object({{"rating", value(raw.rating)}, {"fmps", value(raw.fmps)}});
}

Json error(const FileRatingMirrorFailure &failure)
{
    std::string code;
    switch (failure.code) {
    case Code::InvalidEdit: code = "invalid-edit"; break;
    case Code::StaleSource: code = "stale-source"; break;
    case Code::UnsupportedLayout: code = "unsupported"; break;
    case Code::MalformedContainer: code = "malformed"; break;
    case Code::ResourceLimit: code = "resource-limit"; break;
    case Code::Io: code = "io"; break;
    case Code::StageUnavailable: code = "stage-unavailable"; break;
    case Code::WrongOutput: code = "wrong-output"; break;
    case Code::RatingMismatch: code = "rating-mismatch"; break;
    case Code::PreservationMismatch: code = "preservation-mismatch"; break;
    }
    Json result = Json::object({{"status", code}});
    if (failure.realized) result["fields"] = fields(*failure.realized);
    return result;
}

void write(const Json &result)
{
    std::cout << muzaiten::native::dumpJson(result, -1) << '\n';
}

Json rating(const FileRatingObservation &observed, int legacy)
{
    std::string state;
    switch (observed.state) {
    case FileRatingObservation::State::Missing: state = "missing"; break;
    case FileRatingObservation::State::Exact: state = "exact"; break;
    case FileRatingObservation::State::Invalid: state = "invalid"; break;
    case FileRatingObservation::State::Unsupported: state = "unsupported"; break;
    case FileRatingObservation::State::Ambiguous: state = "ambiguous"; break;
    case FileRatingObservation::State::Scoped: state = "stream-scoped"; break;
    }
    return Json::object({
        {"status", state},
        {"stream", observed.stream ? Json(static_cast<std::int64_t>(*observed.stream)) : Json(nullptr)},
        {"fields", fields(observed.fields)},
        {"exact", observed.value ? Json(*observed.value) : Json(nullptr)},
        {"legacy", legacy},
    });
}

struct Cost {
    long long read = 0, wrote = 0, readCalls = 0;
    Clock::time_point start = Clock::now();

    Cost()
    {
        std::ifstream io("/proc/self/io");
        std::string label;
        long long amount;
        while (io >> label >> amount) {
            if (label == "rchar:") read = amount;
            if (label == "wchar:") wrote = amount;
            if (label == "syscr:") readCalls = amount;
        }
    }

    Json since(const Cost &before) const
    {
        rusage usage{};
        require(getrusage(RUSAGE_SELF, &usage) == 0, "Missing caller resources");
        return Json::object({
            {"read", static_cast<std::int64_t>(read - before.read)},
            {"written", static_cast<std::int64_t>(wrote - before.wrote)},
            {"readCalls", static_cast<std::int64_t>(readCalls - before.readCalls)},
            {"peakKiB", static_cast<std::int64_t>(usage.ru_maxrss)},
            {"ms", std::chrono::duration<double, std::milli>(start - before.start).count()},
        });
    }
};

int check(int argc, char **argv)
{
    require(argc >= 3, "Expected observe, prepare, verify or stale");
    const std::string_view mode(argv[1]);
    const std::string nativePath(argv[2]);
    const auto witness = scanPathWitness(nativePath);
    require(witness.has_value(), "Expected a native source file");
    Track track;
    MetadataBlob::FullMetadata archive;
    if (mode == "legacy-archive") {
        track = TagReader().read(nativePath, &archive);
        require(track.scanError.empty(), "The legacy reader refused the rating fixture");
        const auto archiveBytes = MetadataBlob::encode(archive);
        const auto reopened = MetadataBlob::decodeChecked(archiveBytes.data, archiveBytes.rawSize, 256 * 1024);
        require(reopened.has_value(), "The historical property map could not be reopened");
        write(rating(observeFileRating(*reopened), track.rating0To100));
        return 0;
    }
    const Cost beforeScan;
    const auto observedWitness = TagReader().readObserved(nativePath, witness->signature, track, archive);
    const Cost afterScan;
    if (mode == "probe") {
        if (observedWitness != witness) {
            write(Json::object({
                {"status", "refused"},
                {"error", track.scanError},
                {"scan", afterScan.since(beforeScan)},
            }));
            return 0;
        }
        Json result = rating(observeFileRating(archive), track.rating0To100);
        result["scan"] = afterScan.since(beforeScan);
        write(result);
        return 0;
    }
    require(observedWitness == witness,
        "TagReader refused the selected test source");
    if (mode == "bool-only-archive") {
        archive.ratingStream.reset();
        archive.ratingWholeStreamFile = false;
        const auto encoded = MetadataBlob::encode(archive);
        const auto previous = MetadataBlob::decodeChecked(encoded.data, encoded.rawSize, 256 * 1024);
        require(previous.has_value(), "The older native archive did not reopen");
        write(rating(observeFileRating(*previous), track.rating0To100));
        return 0;
    }
    const auto observed = observeFileRating(archive);
    if (mode == "observe") {
        Json result = rating(observed, track.rating0To100);
        result["scan"] = afterScan.since(beforeScan);
        write(result);
        return 0;
    }
    require(argc == 5, "Expected source, edit and stage coordinate");
    const auto edit = std::string_view(argv[3]) == "clear"
        ? FileRatingEdit(ClearFileRating{}) : FileRatingEdit(SetFileRating{std::stoi(argv[3])});
    const std::string stage(argv[4]);
    if (mode == "stale") {
        archive.tags["TITLE"] = {"Different selected archive"};
        const auto stale = captureRatingMirrorSource(nativePath, *witness, archive);
        require(!stale && stale.error().code == Code::StaleSource, "Accepted an incomplete precondition");
        write(error(stale.error()));
        return 0;
    }
    const auto source = captureRatingMirrorSource(nativePath, *witness, archive);
    const Cost afterCapture;
    if (!source) {
        write(error(source.error()));
        return 0;
    }
    if (mode == "verify") {
        const auto actual = scanPathWitness(stage);
        require(actual.has_value(), "Expected a named output file");
        const auto result = verifyRatingMirrorOutput(*source, edit, stage, *actual);
        write(result ? Json::object({{"status", "verified"}}) : error(result.error()));
        return 0;
    }
    require(mode == "prepare", "Unknown operation");
    const auto result = prepareRatingMirror(*source, edit, stage);
    const Cost afterPrepare;
    if (!result) {
        write(error(result.error()));
        return 0;
    }
    const auto &file = result->file;
    const auto replay = verifyRatingMirrorOutput(*source, edit, file.nativePath, file.witness);
    const Cost afterReuse;
    require(replay && replay->bytes.whole == file.bytes.whole, "Reopened evidence changed");
    const bool staged = result->status == PreparedRatingMirror::Status::VerifiedStage;
    write(Json::object({
        {"status", staged ? "staged" : "already-matching"},
        {"fields", fields(file.fields)},
        {"intended", fields(result->intended)},
        {"scan", afterScan.since(beforeScan)},
        {"capture", afterCapture.since(afterScan)},
        {"prepare", afterPrepare.since(afterCapture)},
        {"verify", afterReuse.since(afterPrepare)},
    }));
    return 0;
}

} // namespace

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        return check(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
