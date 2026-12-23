#include "core/ScanReadWitness.h"
#include "scanner/FileRatingMirror.h"
#include "scanner/TagReader.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/resource.h>

using namespace muzaiten;
using namespace muzaiten::scanner;
using Code = FileRatingMirrorFailure::Code;
using Clock = std::chrono::steady_clock;
using namespace Qt::StringLiterals;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

QJsonObject fields(const FileRatingFields &raw)
{
    const auto value = [](const auto &list) {
        if (!list) return QJsonValue(QJsonValue::Null);
        QJsonArray arr;
        for (const auto &item : *list) arr.append(QString::fromStdString(item));
        return QJsonValue(arr);
    };
    return {{u"rating"_s, value(raw.rating)}, {u"fmps"_s, value(raw.fmps)}};
}

QJsonObject error(const FileRatingMirrorFailure &failure)
{
    QString code;
    switch (failure.code) {
    case Code::InvalidEdit: code = u"invalid-edit"_s; break;
    case Code::StaleSource: code = u"stale-source"_s; break;
    case Code::UnsupportedLayout: code = u"unsupported"_s; break;
    case Code::MalformedContainer: code = u"malformed"_s; break;
    case Code::ResourceLimit: code = u"resource-limit"_s; break;
    case Code::Io: code = u"io"_s; break;
    case Code::StageUnavailable: code = u"stage-unavailable"_s; break;
    case Code::WrongOutput: code = u"wrong-output"_s; break;
    case Code::RatingMismatch: code = u"rating-mismatch"_s; break;
    case Code::PreservationMismatch: code = u"preservation-mismatch"_s; break;
    }
    auto result = QJsonObject{{u"status"_s, code}};
    if (failure.realized) result.insert(u"fields"_s, fields(*failure.realized));
    return result;
}

void write(const QJsonObject &result)
{
    std::cout << QJsonDocument(result).toJson(QJsonDocument::Compact).constData() << '\n';
}

QJsonObject rating(const FileRatingObservation &observed, int legacy)
{
    QString state;
    switch (observed.state) {
    case FileRatingObservation::State::Missing: state = u"missing"_s; break;
    case FileRatingObservation::State::Exact: state = u"exact"_s; break;
    case FileRatingObservation::State::Invalid: state = u"invalid"_s; break;
    case FileRatingObservation::State::Unsupported: state = u"unsupported"_s; break;
    case FileRatingObservation::State::Ambiguous: state = u"ambiguous"_s; break;
    case FileRatingObservation::State::Scoped: state = u"stream-scoped"_s; break;
    }
    return {{u"status"_s, state}, {u"stream"_s, observed.stream ? QJsonValue(qint64(*observed.stream)) : QJsonValue(QJsonValue::Null)}, {u"fields"_s, fields(observed.fields)},
        {u"exact"_s, observed.value ? QJsonValue(*observed.value) : QJsonValue(QJsonValue::Null)},
        {u"legacy"_s, legacy}};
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

    QJsonObject since(const Cost &before) const
    {
        rusage usage{};
        require(getrusage(RUSAGE_SELF, &usage) == 0, "Missing caller resources");
        return {{u"read"_s, read - before.read}, {u"written"_s, wrote - before.wrote},
            {u"readCalls"_s, readCalls - before.readCalls}, {u"peakKiB"_s, static_cast<qint64>(usage.ru_maxrss)},
            {u"ms"_s, std::chrono::duration<double, std::milli>(start - before.start).count()}};
    }
};

int check(int argc, char **argv)
{
    require(argc >= 3, "Expected observe, prepare, verify or stale");
    const std::string_view mode(argv[1]);
    const std::string native(argv[2]);
    const auto witness = scanPathWitness(native);
    require(witness.has_value(), "Expected a native source file");
    Track track;
    MetadataBlob::FullMetadata archive;
    if (mode == "legacy-archive") {
        track = TagReader().read(QString::fromStdString(native), &archive);
        require(track.scanError.isEmpty(), "The legacy reader refused the rating fixture");
        const auto archiveBytes = MetadataBlob::encode(archive);
        const auto reopened = MetadataBlob::decodeChecked(archiveBytes.data, archiveBytes.rawSize, 256 * 1024);
        require(reopened.has_value(), "The historical property map could not be reopened");
        write(rating(observeFileRating(*reopened), track.rating0To100));
        return 0;
    }
    const Cost beforeScan;
    const auto observedWitness = TagReader().readObserved(native, witness->signature, track, archive);
    const Cost afterScan;
    if (mode == "probe") {
        if (observedWitness != witness) {
            write({{u"status"_s, u"refused"_s}, {u"error"_s, track.scanError},
                {u"scan"_s, afterScan.since(beforeScan)}});
            return 0;
        }
        auto result = rating(observeFileRating(archive), track.rating0To100);
        result.insert(u"scan"_s, afterScan.since(beforeScan));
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
        auto result = rating(observed, track.rating0To100);
        result.insert(u"scan"_s, afterScan.since(beforeScan));
        write(result);
        return 0;
    }
    require(argc == 5, "Expected source, edit and stage coordinate");
    const auto edit = std::string_view(argv[3]) == "clear"
        ? FileRatingEdit(ClearFileRating{}) : FileRatingEdit(SetFileRating{std::stoi(argv[3])});
    const std::string stage(argv[4]);
    if (mode == "stale") {
        archive.tags["TITLE"] = {"Different selected archive"};
        const auto stale = captureRatingMirrorSource(native, *witness, archive);
        require(!stale && stale.error().code == Code::StaleSource, "Accepted an incomplete precondition");
        write(error(stale.error()));
        return 0;
    }
    const auto source = captureRatingMirrorSource(native, *witness, archive);
    const Cost afterCapture;
    if (!source) {
        write(error(source.error()));
        return 0;
    }
    if (mode == "verify") {
        const auto actual = scanPathWitness(stage);
        require(actual.has_value(), "Expected a named output file");
        const auto result = verifyRatingMirrorOutput(*source, edit, stage, *actual);
        write(result ? QJsonObject{{u"status"_s, u"verified"_s}} : error(result.error()));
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
    write({{u"status"_s, staged ? u"staged"_s : u"already-matching"_s},
        {u"fields"_s, fields(file.fields)}, {u"intended"_s, fields(result->intended)},
        {u"scan"_s, afterScan.since(beforeScan)}, {u"capture"_s, afterCapture.since(afterScan)},
        {u"prepare"_s, afterPrepare.since(afterCapture)}, {u"verify"_s, afterReuse.since(afterPrepare)}});
    return 0;
}

}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        return check(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
