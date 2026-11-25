#include "TransformCommand.h"

#include "DocumentTransform.h"

#include <algorithm>
#include <charconv>
#include <csignal>
#include <iostream>

namespace {

using namespace muzaiten::musicdata;
volatile std::sig_atomic_t interrupted = 0;

void interrupt(int)
{
    interrupted = 1;
}

bool oneOf(std::string_view value, std::initializer_list<std::string_view> choices)
{
    return std::ranges::find(choices, value) != choices.end();
}

std::uint64_t byteLimit(std::string_view value)
{
    std::uint64_t result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size())
        throw std::invalid_argument("Expected an unsigned byte limit");
    return result;
}

void showReport(const TransformReport &report)
{
    std::cerr << "{\"serialized_bytes\":" << report.serializedBytes
        << ",\"staged_bytes\":" << report.stagedBytes
        << ",\"emitted_bytes\":" << report.emittedBytes
        << ",\"peak_retained_bytes\":" << report.peakRetainedBytes
        << ",\"omitted_records\":" << report.omittedRecords
        << ",\"history_omitted\":" << (report.historyOmitted ? "true" : "false")
        << ",\"playlist_fields_withheld\":" << (report.playlistFieldsWithheld ? "true" : "false") << "}\n";
}

}

std::optional<int> runTransformCommand(int argc, char **argv)
{
    // A relative file can have the same name as an operation. A transform
    // starts with its input path, while the bare reader accepts options here.
    if (argc < 3 || std::string_view(argv[2]).starts_with('-'))
        return std::nullopt;
    const std::string_view operation(argv[1]);
    if (!oneOf(operation, {"dump", "build", "extract", "project", "mzt-route"}))
        return std::nullopt;
    struct sigaction action {};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    TransformOptions options;
    options.cancelled = [] { return interrupted != 0; };
    SharingOptions sharing;
    std::vector<std::string_view> paths;
    std::vector<std::filesystem::path> bases;
    bool metrics = false;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        const auto next = [&] {
            if (++i == argc)
                throw std::invalid_argument("Missing option value");
            return std::string_view(argv[i]);
        };
        if (arg == "--base" && oneOf(operation, {"build", "dump", "extract"}))
            bases.emplace_back(next());
        else if (arg == "--profile") {
            const auto value = next();
            if (!oneOf(value, {"core", "muzaiten"}))
                throw std::invalid_argument("Expected core or muzaiten profile");
            options.reader.structure.profile = value == "core" ? ValueProfile::Core : ValueProfile::Muzaiten;
        } else if (arg == "--include" && operation == "project") {
            const auto value = next();
            if (!oneOf(value, {"public", "personal", "unclassified"}))
                throw std::invalid_argument("Expected public, personal or unclassified");
            sharing.includePublic |= value == "public";
            sharing.includePersonal |= value == "personal";
            sharing.includeUnclassified |= value == "unclassified";
        } else if (arg == "--serialized-bytes")
            options.limits.serializedBytes = byteLimit(next());
        else if (arg == "--staging-bytes" && operation != "mzt-route")
            options.limits.stageBytes = byteLimit(next());
        else if (arg == "--output-bytes" && operation != "mzt-route")
            options.limits.outputBytes = byteLimit(next());
        else if (arg == "--transform-bytes" && operation != "mzt-route")
            options.limits.retainedBytes = byteLimit(next());
        else if (arg == "--twin-line-bytes" && oneOf(operation, {"dump", "build"}))
            options.limits.twinLineBytes = byteLimit(next());
        else if (arg == "--budget-bytes")
            options.reader.structure.decodedBudget = byteLimit(next());
        else if (arg == "--retained-bytes")
            options.reader.retainedBudget = byteLimit(next());
        else if (arg == "--value-bytes")
            options.reader.structure.recordValueBudget = byteLimit(next());
        else if (arg == "--metrics" && operation != "mzt-route")
            metrics = true;
        else if (!arg.starts_with('-') || arg == "-")
            paths.push_back(arg);
        else
            throw std::invalid_argument("Unexpected transform argument");
    }
    const auto wrongPathCount = [&] {
        if (operation == "dump")
            return paths.empty() || paths.size() > 2;
        if (operation == "mzt-route")
            return paths.size() != 1;
        return paths.size() != (operation == "extract" ? 3U : 2U) || paths.back() == "-";
    };
    if (wrongPathCount())
        throw std::invalid_argument("Expected dump FILE [OUT|-], build TWIN OUT, extract FILE PLAYLIST OUT, "
            "project FILE OUT, or mzt-route FILE");
    if (operation == "mzt-route") {
        // A route may choose a stricter local cap than the application ceiling.
        (void)readMztForImport(paths[0], options.reader, options.cancelled,
            std::min(options.limits.serializedBytes, mztRouteSerializedLimit));
        std::cout << "{\"format\":\"mzt\"}\n" << std::flush;
        return std::cout ? 0 : 2;
    }

    TransformReport report;
    if (operation == "dump") {
        const auto destination = paths.size() == 2 && paths[1] != "-" ? paths[1] : std::string_view{};
        report = dumpDocumentTwin(paths[0], destination, std::cout, options, bases);
    } else if (operation == "build") {
        report = buildDocumentTwin(paths[0], paths[1], options, bases);
    } else if (operation == "extract") {
        report = extractPlaylistSection(paths[0], paths[1], paths[2], options, bases);
    } else {
        report = projectSharingDocument(paths[0], paths[1], sharing, options);
    }
    if (report.historyOmitted)
        std::cerr << "history-omitted\n";
    if (report.playlistFieldsWithheld)
        std::cerr << "playlist-fields-withheld\n";
    if (metrics)
        showReport(report);
    return 0;
}
