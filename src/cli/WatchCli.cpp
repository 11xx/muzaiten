#include "cli/WatchCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "ipc/IpcSocket.h"
#include "native/Json.h"
#include "native/Sockets.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {

constexpr int connectTimeoutMs = 2000;
constexpr int replyTimeoutMs = 5000;
constexpr std::size_t maxLineBytes = 64 * 1024 * 1024;
constexpr auto retryInterval = std::chrono::milliseconds(500);

// These members move with time or with bookkeeping, so they never make a line
// on their own. A seek changes "timebase", which stays in the comparison.
Json withoutClock(Json status)
{
    for (const char *key : {"effect_watermark", "opening_cache", "active_jobs"}) status.erase(key);
    if (const auto playback = status.find("playback"); playback != status.end() && playback->is_object()) {
        playback->erase("elapsed");
        playback->erase("elapsed_percent");
    }
    return status;
}

class Printer {
public:
    explicit Printer(bool json) : m_json(json) {}

    // False once the reader has gone.
    bool status(Json status)
    {
        status["ok"] = true;
        if (!m_json) return line(statusHeadline(status));
        Json compared = withoutClock(status);
        if (m_last && *m_last == compared) return true;
        m_last = std::move(compared);
        return line(nj::dumpJsonSafe(status));
    }

    bool stopped()
    {
        m_last.reset();
        return line(m_json ? R"({"ok":false,"running":false})" : "not running");
    }

private:
    bool line(std::string text)
    {
        if (text == m_line) return true;
        m_line = std::move(text);
        return std::puts(m_line.c_str()) >= 0 && std::fflush(stdout) == 0;
    }

    bool m_json;
    std::string m_line;
    std::optional<Json> m_last;
};

enum class End { PlayerClosed, ReaderGone, Refused };

End follow(nj::UnixClientSocket &socket, Printer &out, std::string &error)
{
    const auto send = [&](std::string_view command, Json args) {
        return socket.writeAll(nj::dumpJson(Json{{"command", command}, {"args", std::move(args)}}) + '\n',
                               replyTimeoutMs);
    };
    // `sync` answers with a complete status, and clears a missed-change notice.
    // One queue row keeps the reply small.
    const auto sync = [&] { return send("sync", Json{{"offset", 0}, {"limit", 1}}); };
    if (!send("subscribe", Json{{"domains", Json::array({"playback", "queue"})}}) || !sync())
        return End::PlayerClosed;

    for (;;) {
        const auto text = socket.readLine(maxLineBytes, -1);
        if (!text) return End::PlayerClosed;
        const auto message = nj::parseJson(*text);
        if (!message || !message->is_object()) continue;
        const std::string type = nj::getString(*message, "type");
        if (type.empty() && !nj::getBool(*message, "ok", true)) {
            error = nj::getString(*message, "error", "unknown error");
            return End::Refused;
        }
        if (type == "rebase-required") {
            if (!sync()) return End::PlayerClosed;
            continue;
        }
        if (const Json status = nj::getObjectOrEmpty(*message, "status"); !status.empty()) {
            if (!out.status(status)) return End::ReaderGone;
        }
        if (type == "delta"
            && !send("ack", Json{{"revision", nj::getInt64(*message, "revision")}}))
            return End::PlayerClosed;
    }
}

int refuse(const std::string &message, bool json)
{
    if (json) std::puts(nj::dumpJsonSafe(Json{{"ok", false}, {"error", message}}).c_str());
    else std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
    return 1;
}

} // namespace

std::string statusHeadline(const Json &status)
{
    const Json playback = nj::getObjectOrEmpty(status, "playback");
    const Json track = nj::getObjectOrEmpty(status, "track");
    const std::string title = nj::getString(track, "title");
    const std::string artist = nj::getString(track, "artist");
    const std::string album = nj::getString(track, "album");
    if (title.empty() && artist.empty()) return nj::getString(playback, "state", "stopped");
    return std::format("{}: {} - {}{}", nj::getString(playback, "state"), artist.empty() ? "?" : artist, title,
                       album.empty() ? std::string() : std::format(" [{}]", album));
}

int runWatch(std::vector<std::string> arguments, bool json)
{
    const bool retry = std::erase(arguments, "--retry") > 0;
    if (!arguments.empty()) return refuse("watch accepts only --retry and --json", json);

    const std::string path = IpcSocket::serverPath(AppPaths::stateDir(StoreGeneration::process().profile(), true));
    Printer out(json);
    for (;;) {
        nj::UnixClientSocket socket;
        if (socket.connect(path, connectTimeoutMs)) {
            std::string error;
            switch (follow(socket, out, error)) {
            case End::ReaderGone: return 0;
            case End::Refused: return refuse(error, json);
            case End::PlayerClosed: break;
            }
            if (!out.stopped()) return 0;
            if (!retry) return 0;
        } else if (!retry) {
            return refuse(std::format("cannot connect to {} (is muzaiten running?)", path), json);
        } else if (!out.stopped()) {
            return 0;
        }
        std::this_thread::sleep_for(retryInterval);
    }
}
