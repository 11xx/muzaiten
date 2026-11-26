#include "musicdata/AdapterRequest.h"
#include "musicdata/AdapterView.h"
#include "musicdata/Twin.h"

#include <csignal>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

namespace {

template<class Work>
void requireCancelled(Work work)
{
    try {
        work();
    } catch (const CodecError &error) {
        if (std::string_view(error.what()) == "CANCELLED")
            return;
        throw;
    }
    throw std::runtime_error("Expected CANCELLED");
}

std::pair<std::size_t, std::size_t> countState(const fs::path &state)
{
    std::size_t sources = 0, holdings = 0;
    visitAdapterState(state, [&](const AdapterDocument &, ByteView) { ++sources; },
        [&](ByteView) { ++holdings; });
    return {sources, holdings};
}

void runStatefulCancel(const fs::path &scratch, const fs::path &minimalMzt)
{
    const auto check = [](bool condition, const char *message) {
        if (!condition)
            throw std::runtime_error(message);
    };

    // Mutable cancellation predicate on importAdapterDocument must fire at the
    // exact threshold across TransformContext and AdapterDatabase with zero writes.
    const auto importStore1 = scratch / "import-1";
    initAdapterStore(importStore1);
    {
        AdapterOptions options;
        options.io.cancelled = [n = 0]() mutable { return ++n >= 20; };
        requireCancelled([&] { (void)importAdapterDocument(importStore1, minimalMzt, options); });
        const auto [sources, holdings] = countState(importStore1);
        check(sources == 0 && holdings == 0, "import-1 committed records after cancellation");
    }

    const auto importStore2 = scratch / "import-2";
    initAdapterStore(importStore2);
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls]() mutable {
            ++calls;
            return ++n >= 20;
        };
        requireCancelled([&] { (void)importAdapterDocument(importStore2, minimalMzt, options); });
        const auto [sources, holdings] = countState(importStore2);
        check(calls == 20 && sources == 0 && holdings == 0, "import-2 did not cancel at evaluation 20");
    }

    // Measuring total evaluations and cancelling on the final checkpoint proves
    // every adapter entry point polls one shared cancellation instance.
    const auto baseStore = scratch / "import-base";
    initAdapterStore(baseStore);
    unsigned importTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++importTotal;
            return false;
        };
        check(importAdapterDocument(baseStore, minimalMzt, options) == ImportOutcome::Absorbed, "base import failed");
        check(importTotal >= 20 && countState(baseStore).first == 4, "unexpected base import state");
    }
    const auto importLast = scratch / "import-last";
    initAdapterStore(importLast);
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, importTotal]() mutable {
            ++calls;
            return ++n >= importTotal;
        };
        requireCancelled([&] { (void)importAdapterDocument(importLast, minimalMzt, options); });
        const auto [sources, holdings] = countState(importLast);
        check(calls == importTotal && sources == 0 && holdings == 0, "import-last split predicate state");
    }

    // initAdapterStore
    unsigned initTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++initTotal;
            return false;
        };
        initAdapterStore(scratch / "init-count", options);
        check(initTotal >= 2, "unexpected init checkpoint count");
    }
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, initTotal]() mutable {
            ++calls;
            return ++n >= initTotal;
        };
        requireCancelled([&] { initAdapterStore(scratch / "init-cancel", options); });
        check(calls == initTotal, "initAdapterStore split predicate state");
    }

    // exportAdapterPlaylist
    constexpr std::string_view playlist = "playlist_00000000000000000000000001";
    unsigned exportTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++exportTotal;
            return false;
        };
        (void)exportAdapterPlaylist(baseStore, playlist, scratch / "export-ok.mzt", options);
        check(exportTotal >= 3, "unexpected export checkpoint count");
    }
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, exportTotal]() mutable {
            ++calls;
            return ++n >= exportTotal;
        };
        const auto cancelledOut = scratch / "export-cancel.mzt";
        requireCancelled([&] { (void)exportAdapterPlaylist(baseStore, playlist, cancelledOut, options); });
        check(calls == exportTotal && !fs::exists(cancelledOut), "exportAdapterPlaylist split predicate state");
    }

    // exportAdapterHistory
    const HistorySelection selection{{"listener_00000000000000000000000001"}, std::nullopt};
    unsigned historyTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++historyTotal;
            return false;
        };
        (void)exportAdapterHistory(baseStore, selection, scratch / "history-ok.mhm", std::nullopt, options);
        check(historyTotal >= 3, "unexpected history export checkpoint count");
    }
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, historyTotal]() mutable {
            ++calls;
            return ++n >= historyTotal;
        };
        const auto cancelledOut = scratch / "history-cancel.mhm";
        requireCancelled([&] { (void)exportAdapterHistory(baseStore, selection, cancelledOut, std::nullopt, options); });
        check(calls == historyTotal && !fs::exists(cancelledOut), "exportAdapterHistory split predicate state");
    }

    // queryAdapterView
    const auto parseRequest = [](const std::string &json, std::string_view twinMember = {}) {
        std::istringstream input(json);
        return readAdapterRequest(input, {}, twinMember);
    };
    const auto viewRequest = parseRequest("{\"view\":\"diagnostics\"}");
    unsigned viewTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++viewTotal;
            return false;
        };
        std::ostringstream out;
        queryAdapterView(baseStore, viewRequest, out, options);
        check(viewTotal >= 3 && !out.str().empty(), "unexpected view checkpoint count");
    }
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, viewTotal]() mutable {
            ++calls;
            return ++n >= viewTotal;
        };
        std::ostringstream out;
        requireCancelled([&] { queryAdapterView(baseStore, viewRequest, out, options); });
        check(calls == viewTotal && out.str().empty(), "queryAdapterView split predicate state");
    }

    // writeAdapterAnnotation (cancel on the pre-commit transaction checkpoint)
    const std::string writeJson =
        "{\"listener\":\"listener_00000000000000000000000001\","
        "\"subject\":\"recording_00000000000000000000000001\","
        "\"kind\":\"rating/1\",\"state\":\"set\",\"value\":80,"
        "\"origin\":\"origin_00000000000000000000000001\",\"at\":10,"
        "\"edit\":\"edit_00000000000000000000000001\",\"trust\":{\"all\":true}}";
    const auto writeStore1 = scratch / "write-1";
    const auto writeStore2 = scratch / "write-2";
    initAdapterStore(writeStore1);
    (void)importAdapterDocument(writeStore1, minimalMzt);
    initAdapterStore(writeStore2);
    (void)importAdapterDocument(writeStore2, minimalMzt);
    unsigned writeTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++writeTotal;
            return false;
        };
        std::ostringstream out;
        writeAdapterAnnotation(writeStore1, parseRequest(writeJson, "value"), out, options);
        check(writeTotal >= 3 && countState(writeStore1).second == 2, "unexpected write checkpoint count");
    }
    {
        unsigned calls = 0;
        const unsigned preCommit = writeTotal - 1;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, preCommit]() mutable {
            ++calls;
            return ++n >= preCommit;
        };
        std::ostringstream out;
        requireCancelled([&] { writeAdapterAnnotation(writeStore2, parseRequest(writeJson, "value"), out, options); });
        check(calls == preCommit && out.str().empty() && countState(writeStore2).second == 1,
            "writeAdapterAnnotation split predicate state or committed after cancel");
    }

    // visitAdapterState
    unsigned visitTotal = 0;
    {
        AdapterOptions options;
        options.io.cancelled = [&] {
            ++visitTotal;
            return false;
        };
        visitAdapterState(baseStore, [](const AdapterDocument &, ByteView) {}, [](ByteView) {}, options);
        check(visitTotal >= 3, "unexpected visit checkpoint count");
    }
    {
        unsigned calls = 0;
        AdapterOptions options;
        options.io.cancelled = [n = 0, &calls, visitTotal]() mutable {
            ++calls;
            return ++n >= visitTotal;
        };
        requireCancelled([&] {
            visitAdapterState(baseStore, [](const AdapterDocument &, ByteView) {}, [](ByteView) {}, options);
        });
        check(calls == visitTotal, "visitAdapterState split predicate state");
    }
}

}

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
    } else if (argc == 4 && operation == "stateful-cancel") {
        runStatefulCancel(state, argv[3]);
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
