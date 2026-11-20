#include "AdapterCommand.h"

#include "AdapterStore.h"
#include "AdapterRequest.h"
#include "AdapterView.h"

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

std::uint64_t byteLimit(std::string_view value)
{
    std::uint64_t limit = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), limit);
    if (error != std::errc{} || end != value.data() + value.size())
        throw std::invalid_argument("Expected an unsigned MZT byte limit");
    return limit;
}

}

std::optional<int> runAdapterCommand(int argc, char **argv)
{
    // Preserve the bare reader for a file with an operation name.
    if (argc < 3 || std::string_view(argv[2]).starts_with('-'))
        return std::nullopt;
    const std::string_view operation(argv[1]);
    if (operation != "init" && operation != "import" && operation != "export" && operation != "export-history"
        && operation != "view" && operation != "write")
        return std::nullopt;

    struct sigaction action {};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    AdapterOptions options;
    options.io.cancelled = [] { return interrupted != 0; };
    if (argc >= 5 && std::string_view(argv[argc - 2]) == "--profile") {
        const std::string_view profile(argv[argc - 1]);
        if (profile == "muzaiten")
            options.io.reader.structure.profile = ValueProfile::Muzaiten;
        else if (profile != "core")
            throw std::invalid_argument("Expected core or muzaiten profile");
        argc -= 2;
    }
    if (operation == "init" && argc == 3) {
        initAdapterStore(argv[2], options);
    } else if (operation == "import" && (argc == 4 || (argc == 6 && std::string_view(argv[4]) == "--mzt-bytes"))) {
        if (argc == 6)
            options.mztBytes = byteLimit(argv[5]);
        if (importAdapterDocument(argv[2], argv[3], options) == ImportOutcome::Proposal)
            std::cout << "{\"outcome\":\"proposal\"}\n" << std::flush;
        return std::cout ? 0 : 2;
    } else if ((operation == "view" || operation == "write") && argc == 4) {
        const auto twinMember = operation == "write" ? std::string_view("value") : std::string_view{};
        auto request = std::string_view(argv[3]) == "-"
            ? readAdapterRequest(std::cin, options, twinMember) : readAdapterRequest(argv[3], options, twinMember);
        if (operation == "view")
            queryAdapterView(argv[2], request, std::cout, options);
        else
            writeAdapterAnnotation(argv[2], std::move(request), std::cout, options);
    } else if ((operation == "export" || operation == "export-history")
        && (argc == 6 || argc == 7) && std::string_view(argv[5]) != "-") {
        const std::string_view profile(argv[4]);
        std::optional<SharingOptions> sharing;
        if (profile == "sharing")
            sharing = argc == 7 ? readAdapterPolicy(argv[6], options) : SharingOptions{};
        else if (profile != "private" || argc != 6)
            throw std::invalid_argument("Expected private or sharing, with an optional policy for sharing");
        if (operation == "export")
            (void)exportAdapterPlaylist(argv[2], argv[3], argv[5], sharing, options);
        else
            (void)exportAdapterHistory(argv[2], readAdapterSelection(argv[3], options), argv[5], sharing, options);
    } else {
        throw std::invalid_argument("Expected init STATE_DIR, import STATE_DIR FILE [--mzt-bytes N], "
            "export STATE_DIR PLAYLIST_ID private|sharing OUT [POLICY.json], "
            "export-history STATE_DIR SELECTION.json private|sharing OUT [POLICY.json], "
            "view STATE_DIR QUERY.json, or write STATE_DIR WRITE.json");
    }
    return 0;
}
