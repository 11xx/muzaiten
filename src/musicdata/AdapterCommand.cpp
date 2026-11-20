#include "AdapterCommand.h"

#include "AdapterStore.h"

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
    if (operation != "init" && operation != "import" && operation != "export")
        return std::nullopt;

    struct sigaction action {};
    action.sa_handler = interrupt;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    AdapterOptions options;
    options.io.cancelled = [] { return interrupted != 0; };
    if (operation == "init" && argc == 3) {
        initAdapterStore(argv[2], options);
    } else if (operation == "import" && (argc == 4 || (argc == 6 && std::string_view(argv[4]) == "--mzt-bytes"))) {
        if (argc == 6)
            options.mztBytes = byteLimit(argv[5]);
        if (importAdapterDocument(argv[2], argv[3], options) == ImportOutcome::Proposal)
            std::cout << "{\"outcome\":\"proposal\"}\n" << std::flush;
        return std::cout ? 0 : 2;
    } else if (operation == "export" && argc == 6 && std::string_view(argv[4]) == "private"
        && std::string_view(argv[5]) != "-") {
        (void)exportAdapterPlaylist(argv[2], argv[3], argv[5], options);
    } else {
        throw std::invalid_argument("Expected init STATE_DIR, import STATE_DIR FILE [--mzt-bytes N], "
            "or export STATE_DIR PLAYLIST_ID private OUT");
    }
    return 0;
}
