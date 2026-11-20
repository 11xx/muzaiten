#include "musicdata/AdapterRequest.h"
#include "musicdata/AdapterView.h"
#include "musicdata/Twin.h"

#include <csignal>
#include <iostream>

using namespace muzaiten::musicdata;

int main(int argc, char **argv)
try {
    if (argc < 3)
        return 2;
    const std::string_view operation(argv[1]);
    const std::filesystem::path state(argv[2]);
    if (operation == "sources") {
        visitAdapterState(state, [](const AdapterDocument &document, ByteView raw) {
            std::cout << (document.outcome == ImportOutcome::Proposal ? 'P' : 'A') << ' ' << dumpTwinRecord(raw);
        }, {});
    } else if (operation == "holdings") {
        visitAdapterState(state, {}, [](ByteView raw) { std::cout << dumpTwinRecord(raw); });
    } else if (argc == 4 && (operation == "view-stage-budget" || operation == "view-output-budget")) {
        AdapterOptions options;
        const auto request = readAdapterRequest(argv[3], options);
        if (operation == "view-stage-budget")
            options.io.limits.stageBytes = 64;
        else
            options.io.limits.outputBytes = 64;
        queryAdapterView(state, request, std::cout, options);
    } else if (argc == 4 && (operation == "write-stage-budget" || operation == "write-output-budget")) {
        AdapterOptions options;
        auto request = readAdapterRequest(argv[3], options, "value");
        if (operation == "write-stage-budget")
            options.io.limits.stageBytes = 64;
        else
            options.io.limits.outputBytes = 64;
        writeAdapterAnnotation(state, std::move(request), std::cout, options);
    } else if (argc == 4 && (operation == "cancel" || operation == "crash")) {
        AdapterOptions options;
        options.io.cancelled = [&] {
            std::error_code error;
            const auto journal = state / "music-data.sqlite3-journal";
            const auto size = std::filesystem::file_size(journal, error);
            if (error || size <= 512)
                return false;
            if (operation == "crash") {
                std::cout << "journal open\n" << std::flush;
                std::raise(SIGSTOP);
            }
            return true;
        };
        (void)importAdapterDocument(state, argv[3], options);
    } else {
        return 2;
    }
    return std::cout ? 0 : 2;
} catch (const CodecError &error) {
    std::cerr << error.what() << '\n';
    const std::string_view rule(error.what());
    return rule == "CANCELLED" ? 4 : rule == "RESOURCE-REFUSED" ? 3 : 1;
}
