#include "cli/ListensCli.h"

#include "app/StoreGeneration.h"
#include "native/Json.h"
#include "runtime/LibraryReader.h"
#include "scrobble/ListenBrainzScrobbler.h"
#include "scrobble/ListenHistoryStore.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <format>
#include <utility>

using muzaiten::native::Json;
namespace nj = muzaiten::native;

int runListensExport(std::vector<std::string> arguments, bool json)
{
    const auto refuse = [json](const std::string &message) {
        if (json) std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
        else std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
        return 1;
    };
    if (arguments.size() != 1 || (arguments.front().starts_with('-') && arguments.front() != "-"))
        return refuse("Usage: muzaiten export listens FILE, or - for standard output");
    const std::string &path = arguments.front();
    const bool toStdout = path == "-";

    const auto stores = StoreGeneration::process();
    const auto selected = stores.selectedHistory();
    std::unique_ptr<ListenHistoryStore> history;
    if (!selected) {
        history = std::make_unique<ListenHistoryStore>(stores.history(false).path(), ListenHistoryStore::Access::ReadOnly);
        if (!history->isOpen()) return refuse("There is no listening history to export yet");
    }

    std::FILE *out = stdout;
    if (!toStdout) {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return refuse(std::format("Could not create {}: {}", path, std::strerror(errno)));
        out = ::fdopen(fd, "w");
    }
    std::int64_t written = 0;
    std::int64_t undated = 0;
    const auto write = [&](const ListenHistoryStore::HistoryRow &row) {
        if (!row.timeKnown) {
            ++undated;
            return true;
        }
        Json listen = ListenBrainzScrobbler::listenObject(row.track, row.listenedAtSecs);
        if (!row.locallyRecorded) {
            for (const char *key : {"media_player", "submission_client", "submission_client_version"})
                listen["track_metadata"]["additional_info"].erase(key);
        }
        const std::string line = nj::dumpJsonSafe(listen) + '\n';
        ++written;
        return std::fwrite(line.data(), 1, line.size(), out) == line.size();
    };
    std::string error;
    if (selected) {
        if (const auto visited = LibraryReader::visitListens(*selected, write); !visited) error = visited.error();
    } else if (!history->visitListens(write)) {
        error = history->lastError().empty() ? "Could not read the listening history" : history->lastError();
    }
    const bool stored = std::fflush(out) == 0 && std::ferror(out) == 0 && (toStdout || ::fsync(::fileno(out)) == 0);
    if (error.empty() && !stored) error = std::format("Could not write {}", toStdout ? "standard output" : path);
    if (!toStdout) {
        std::fclose(out);
        if (!error.empty()) ::unlink(path.c_str());
    }
    if (!error.empty()) return refuse(error);
    if (toStdout) return 0;
    if (json) std::puts(nj::dumpJsonSafe(Json{{"ok", true}, {"listens", written}, {"undated", undated}}).c_str());
    else std::printf("exported %lld listens\n", static_cast<long long>(written));
    if (undated > 0 && !json)
        std::fprintf(stderr, "muzaiten: left out %lld listens without a time\n", static_cast<long long>(undated));
    return 0;
}
