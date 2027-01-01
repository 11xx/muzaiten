#pragma once

// A private PipeWire graph for routing tests: its own pipewire, pipewire-pulse
// and policy-only WirePlumber, with sockets, configuration and state in a
// temporary directory. It holds only the null sinks a test creates, never a
// hardware device. The calling process's environment is pointed at it, so
// GStreamer's pulsesink and every pw/pactl helper reach this graph alone.

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/Json.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

namespace nt {

class PrivateAudioGraph final {
public:
    PrivateAudioGraph() = default;
    PrivateAudioGraph(const PrivateAudioGraph &) = delete;
    PrivateAudioGraph &operator=(const PrivateAudioGraph &) = delete;

    ~PrivateAudioGraph()
    {
        for (auto it = daemons_.rbegin(); it != daemons_.rend(); ++it) {
            stopDaemon(*it);
        }
        daemons_.clear();
        envGuards_.clear();
    }

    // The configuration that belongs to an installed tool. It sits beside the
    // tool's own prefix, which is not /usr on every system.
    static std::optional<std::filesystem::path> findConfig(std::string_view tool, std::string_view relative)
    {
        std::vector<std::filesystem::path> bases;
        if (const auto program = nt::findExecutable(tool)) {
            const std::filesystem::path path(*program);
            std::error_code error;
            for (const auto &location : {path, std::filesystem::canonical(path, error)}) {
                if (!location.empty()) bases.push_back(location.parent_path().parent_path() / "share");
            }
        }
        bases.insert(bases.end(), {"/usr/share", "/usr/local/share", "/etc"});
        for (const auto &base : bases) {
            const auto source = base / std::filesystem::path(relative);
            if (nt::fileExists(source)) return source;
        }
        return std::nullopt;
    }

    // Start the graph. Returns false with *reason set when the tooling is
    // missing (the caller skips) or when isolation cannot be confirmed.
    bool start(std::string *reason)
    {
        auto fail = [&](std::string msg) {
            if (reason != nullptr) {
                *reason = std::move(msg);
            }
            return false;
        };

        for (const char *tool : {"pipewire", "pipewire-pulse", "wireplumber", "pactl", "parec",
                                 "pw-dump", "pw-metadata"}) {
            if (!nt::findExecutable(tool).has_value()) {
                return fail(std::string(tool) + " is not installed");
            }
        }
        if (!root_.isValid()) {
            return fail("no temporary directory");
        }

        const auto config = root_.filePath("config");
        if (!root_.mkpath("config")) {
            return fail("could not create config directory");
        }
        for (const char *name : {"pipewire.conf", "pipewire-pulse.conf", "client.conf"}) {
            if (!copyConfig("pipewire", std::string("pipewire/") + name, config / name)) {
                return fail(std::string("PipeWire configuration ") + name + " not found");
            }
        }
        if (!copyConfig("wireplumber", "wireplumber/wireplumber.conf", config / "wireplumber.conf")) {
            return fail("WirePlumber configuration not found");
        }

        const std::string runtime = root_.pathString();
        const std::string configStr = config.string();
        for (const char *name : {"PIPEWIRE_REMOTE", "PIPEWIRE_RUNTIME_DIR", "PULSE_SERVER",
                                 "PULSE_RUNTIME_PATH", "PULSE_COOKIE", "PULSE_CLIENTCONFIG"}) {
            envGuards_.push_back(nt::ScopedEnv::unset(name));
        }
        envGuards_.emplace_back("XDG_RUNTIME_DIR", runtime);
        envGuards_.emplace_back("PIPEWIRE_RUNTIME_DIR", runtime);
        envGuards_.emplace_back("PIPEWIRE_REMOTE", "pipewire-0");
        envGuards_.emplace_back("PIPEWIRE_CONFIG_DIR", configStr);
        envGuards_.emplace_back("WIREPLUMBER_CONFIG_DIR", configStr);
        envGuards_.emplace_back("XDG_CONFIG_HOME", configStr);
        envGuards_.emplace_back("XDG_STATE_HOME", runtime + "/state");
        envGuards_.emplace_back("XDG_CACHE_HOME", runtime + "/cache");
        envGuards_.emplace_back("PULSE_RUNTIME_PATH", runtime + "/pulse");
        envGuards_.emplace_back("PULSE_SERVER", "unix:" + runtime + "/pulse/native");
        envGuards_.emplace_back("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + runtime + "/no-bus");

        launch("pipewire", {"-c", "pipewire.conf"});
        if (!waitFor([&] { return nt::fileExists(root_.filePath("pipewire-0")); })) {
            return fail("private pipewire did not start");
        }
        launch("wireplumber", {"-p", "policy", "-c", "wireplumber.conf"});
        launch("pipewire-pulse", {"-c", "pipewire-pulse.conf"});
        if (!waitFor([&] { return nt::fileExists(root_.filePath("pulse/native")); })) {
            return fail("private pipewire-pulse did not start");
        }

        // Isolation must hold before anything is created or moved.
        const std::string info = run({"pactl", "info"});
        if (info.find(runtime) == std::string::npos) {
            return fail("pactl does not reach the private server");
        }
        if (hasHardwareDevice()) {
            return fail("the private graph unexpectedly holds a hardware device");
        }
        return true;
    }

    std::string run(const std::vector<std::string> &command, bool *ok = nullptr) const
    {
        if (command.empty()) {
            if (ok != nullptr) {
                *ok = false;
            }
            return {};
        }
        std::vector<std::string> args(command.begin() + 1, command.end());
        const auto res = nt::runProcess(command.front(), std::move(args), 8000);
        if (ok != nullptr) {
            *ok = res.ok();
        }
        return trimAscii(res.stdoutData);
    }

    // Create a silent null sink named |name|; returns its module id. With
    // |device| the sink says that it belongs to that device id.
    std::string addSink(std::string_view name, std::string_view description = {}, int device = 0)
    {
        std::vector<std::string> command{
            "pactl", "load-module", "module-null-sink", "sink_name=" + std::string(name)};
        if (!description.empty()) {
            command.push_back("sink_properties=\"device.description='" + std::string(description) + "'\"");
        } else if (device != 0) {
            command.push_back("sink_properties=device.id=" + std::to_string(device));
        }
        const std::string module = run(command);
        waitFor([&] {
            const auto names = sinkNames();
            return std::ranges::find(names, name) != names.end();
        });
        return module;
    }

    void removeModule(std::string_view module)
    {
        (void)run({"pactl", "unload-module", std::string(module)});
    }

    // Returns whether the server reports |name| as the default afterwards.
    bool setDefaultSink(std::string_view name)
    {
        const std::string nameStr(name);
        return applyUntilVisible(
            [&] { (void)run({"pactl", "set-default-sink", nameStr}); },
            [&] { return run({"pactl", "get-default-sink"}) == nameStr; });
    }

    [[nodiscard]] std::vector<std::string> sinkNames() const
    {
        std::vector<std::string> names;
        const auto sinks = listJson("sinks");
        if (!sinks.is_array()) {
            return names;
        }
        for (const auto &sink : sinks.asArray()) {
            names.push_back(muzaiten::native::getString(sink, "name"));
        }
        return names;
    }

    // Playback streams as {index, effective sink name} pairs. pipewire-pulse
    // derives the sink from the stream's actual links.
    [[nodiscard]] std::vector<std::pair<int, std::string>> streams() const
    {
        std::unordered_map<int, std::string> sinkByIndex;
        const auto sinks = listJson("sinks");
        if (sinks.is_array()) {
            for (const auto &sink : sinks.asArray()) {
                sinkByIndex.emplace(
                    muzaiten::native::getInt(sink, "index"),
                    muzaiten::native::getString(sink, "name"));
            }
        }
        std::vector<std::pair<int, std::string>> result;
        const auto inputs = listJson("sink-inputs");
        if (inputs.is_array()) {
            for (const auto &input : inputs.asArray()) {
                const int idx = muzaiten::native::getInt(input, "index");
                const int sinkIdx = muzaiten::native::getInt(input, "sink");
                const auto it = sinkByIndex.find(sinkIdx);
                result.emplace_back(idx, it != sinkByIndex.end() ? it->second : std::string{});
            }
        }
        return result;
    }

    // Effective sink of the only playback stream, or empty when there is none.
    [[nodiscard]] std::string route() const
    {
        const auto all = streams();
        return all.size() == 1 ? all.front().second : std::string{};
    }

    [[nodiscard]] int streamIndex() const
    {
        const auto all = streams();
        return all.size() == 1 ? all.front().first : -1;
    }

    // The target the playback stream requested when it was created (its
    // node's target.object property), as distinct from where it is linked.
    // Returns std::nullopt when no playback stream is observed within |ms|,
    // and an empty string when an observed stream carries no explicit target.
    [[nodiscard]] std::optional<std::string> requestedTarget(int ms = 3000) const
    {
        std::optional<std::string> target;
        waitFor([&] {
            const auto parsed = muzaiten::native::parseJsonArray(run({"pw-dump"}));
            if (!parsed) {
                return false;
            }
            for (const auto &value : parsed->asArray()) {
                const auto *info = muzaiten::native::getObject(value, "info");
                const auto *props = info != nullptr ? muzaiten::native::getObject(*info, "props") : nullptr;
                if (props != nullptr
                    && muzaiten::native::getString(*props, "media.class") == "Stream/Output/Audio") {
                    target = muzaiten::native::getString(*props, "target.object");
                    return true;
                }
            }
            return false;
        }, ms);
        return target;
    }

    // Move the only playback stream the way Wiremix does: clear the stream's
    // target.object metadata, then write the sink's node id as target.node.
    // Returns whether the stream is linked to |sink| afterwards.
    bool mixerMove(std::string_view sink)
    {
        const std::string sinkStr(sink);
        return applyUntilVisible([&] {
            const auto parsed = muzaiten::native::parseJsonArray(run({"pw-dump"}));
            if (!parsed) {
                return;
            }
            int streamId = -1;
            int sinkId = -1;
            for (const auto &object : parsed->asArray()) {
                const auto *info = muzaiten::native::getObject(object, "info");
                const auto *props = info != nullptr ? muzaiten::native::getObject(*info, "props") : nullptr;
                if (props == nullptr) {
                    continue;
                }
                const std::string mediaClass = muzaiten::native::getString(*props, "media.class");
                if (mediaClass == "Stream/Output/Audio") {
                    streamId = muzaiten::native::getInt(object, "id", -1);
                } else if (mediaClass == "Audio/Sink"
                           && muzaiten::native::getString(*props, "node.name") == sinkStr) {
                    sinkId = muzaiten::native::getInt(object, "id", -1);
                }
            }
            (void)run({"pw-metadata", "-n", "default", "-d", std::to_string(streamId), "target.object"});
            (void)run({"pw-metadata", "-n", "default", std::to_string(streamId), "target.node",
                       std::to_string(sinkId), "Spa:Id"});
        }, [&] { return route() == sinkStr; });
    }

    // Move the only playback stream through the PulseAudio protocol.
    // Returns whether the stream is linked to |sink| afterwards.
    bool pulseMove(std::string_view sink)
    {
        const std::string sinkStr(sink);
        return applyUntilVisible(
            [&] {
                (void)run({"pactl", "move-sink-input", std::to_string(streamIndex()), sinkStr});
            },
            [&] { return route() == sinkStr; });
    }

    // Whether audible (non-zero) samples reach |sink| within |ms|, read from
    // its monitor.
    [[nodiscard]] std::vector<std::int16_t> capture(std::string_view sink, int ms = 800) const
    {
        nt::AsyncProcess recorder;
        nt::ProcessSpec spec;
        spec.executable = "parec";
        spec.args = {
            "--raw",
            "--format=s16le",
            "--channels=1",
            "--rate=8000",
            "--latency-msec=50",
            "--device=" + std::string(sink) + ".monitor",
        };
        if (!recorder.start(spec) || !recorder.waitForStarted(3000)) {
            return {};
        }
        nt::wait(ms);
        (void)recorder.sendSignal(SIGINT);
        if (!recorder.waitForFinished(3000)) {
            recorder.kill();
            (void)recorder.waitForFinished(3000);
        }
        const std::string data = recorder.readAllStandardOutput();
        std::vector<std::int16_t> samples;
        samples.reserve(data.size() / 2);
        for (std::size_t i = 0; i + 1 < data.size(); i += 2) {
            const auto lo = static_cast<std::uint8_t>(data[i]);
            const auto hi = static_cast<std::uint8_t>(data[i + 1]);
            samples.push_back(static_cast<std::int16_t>(
                static_cast<std::uint16_t>(lo) | (static_cast<std::uint16_t>(hi) << 8u)));
        }
        return samples;
    }

    [[nodiscard]] bool carriesAudio(std::string_view sink, int ms = 800) const
    {
        return std::ranges::count_if(capture(sink, ms), [](std::int16_t sample) {
            return sample > 1000 || sample < -1000;
        }) > 100;
    }

    // The pitch in Hz of a single tone on |sink|, 0 when it is silent.
    [[nodiscard]] double pitch(std::string_view sink, int ms = 1500) const
    {
        // Rises are counted only past a threshold on both sides, so noise near
        // zero does not count.
        bool low = false;
        std::size_t last = 0;
        std::vector<std::size_t> periods;
        const auto samples = capture(sink, ms);
        for (std::size_t i = 0; i < samples.size(); ++i) {
            if (samples[i] < -1000) low = true;
            if (samples[i] <= 1000 || !low) continue;
            low = false;
            if (last > 0) periods.push_back(i - last);
            last = i;
        }
        if (periods.size() < 20) return 0.0;
        // The middle half of the periods: a dropout on a busy machine makes a few
        // of them long, a wrong format changes all of them.
        std::ranges::sort(periods);
        if (periods.back() > 400) // 50 ms
            std::fprintf(stderr, "%zu waves, with a gap of %zu ms\n", periods.size(), periods.back() / 8);
        const auto quarter = static_cast<std::ptrdiff_t>(periods.size() / 4);
        const auto sum = std::accumulate(periods.begin() + quarter, periods.end() - quarter, std::size_t{0});
        return 8000.0 * static_cast<double>(periods.size() - 2 * static_cast<std::size_t>(quarter)) / static_cast<double>(sum);
    }

    template <typename Predicate>
    static bool waitFor(Predicate predicate, int ms = 8000)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, ms));
        while (std::chrono::steady_clock::now() < deadline) {
            if (predicate()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return static_cast<bool>(predicate());
    }

private:
    static std::string trimAscii(std::string_view sv)
    {
        std::size_t first = 0;
        while (first < sv.size()
               && (sv[first] == ' ' || sv[first] == '\t' || sv[first] == '\r' || sv[first] == '\n')) {
            ++first;
        }
        std::size_t last = sv.size();
        while (last > first
               && (sv[last - 1] == ' ' || sv[last - 1] == '\t'
                   || sv[last - 1] == '\r' || sv[last - 1] == '\n')) {
            --last;
        }
        return std::string(sv.substr(first, last - first));
    }

    // Issue |change| until |visible| holds, at most four times. A metadata
    // write from a short-lived client can be lost under CPU contention when
    // pipewire-pulse acknowledges a write to pactl before it reaches the graph.
    template <typename Change, typename Visible>
    static bool applyUntilVisible(Change change, Visible visible)
    {
        for (int attempt = 0; attempt < 4; ++attempt) {
            change();
            if (waitFor(visible, 2000)) {
                return true;
            }
        }
        return false;
    }

    static bool copyConfig(std::string_view tool, std::string_view relative, const std::filesystem::path &destination)
    {
        const auto source = findConfig(tool, relative);
        return source.has_value() && nt::copyFile(*source, destination, true);
    }

    void launch(std::string_view program, const std::vector<std::string> &arguments)
    {
        const std::string progStr(program);
        const std::filesystem::path logPath = root_.filePath(progStr + ".log");
        std::vector<std::string> argvStrings;
        argvStrings.reserve(1 + arguments.size());
        argvStrings.push_back(progStr);
        for (const auto &arg : arguments) {
            argvStrings.push_back(arg);
        }
        std::vector<char *> argvPtrs;
        argvPtrs.reserve(argvStrings.size() + 1);
        for (auto &s : argvStrings) {
            argvPtrs.push_back(s.data());
        }
        argvPtrs.push_back(nullptr);

        const pid_t pid = ::fork();
        if (pid < 0) {
            return;
        }
        if (pid == 0) {
            (void)::setpgid(0, 0);
            (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
            const int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
            if (logFd >= 0) {
                (void)::dup2(logFd, STDOUT_FILENO);
                (void)::dup2(logFd, STDERR_FILENO);
                if (logFd > STDERR_FILENO) {
                    ::close(logFd);
                }
            }
            ::execvp(progStr.c_str(), argvPtrs.data());
            ::_exit(127);
        }
        daemons_.push_back(pid);
    }

    static void stopDaemon(pid_t pid) noexcept
    {
        if (pid <= 0) {
            return;
        }
        (void)::kill(-pid, SIGTERM);
        int status = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadline) {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid || (w < 0 && errno != EINTR)) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        (void)::kill(-pid, SIGKILL);
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }

    [[nodiscard]] muzaiten::native::Json listJson(std::string_view kind) const
    {
        const auto parsed = muzaiten::native::parseJsonArray(
            run({"pactl", "-f", "json", "list", std::string(kind)}));
        return parsed ? *parsed : muzaiten::native::Json::array();
    }

    [[nodiscard]] bool hasHardwareDevice() const
    {
        const auto parsed = muzaiten::native::parseJsonArray(run({"pw-dump"}));
        if (!parsed || parsed->empty()) {
            return true; // unreadable: do not assume isolation
        }
        for (const auto &value : parsed->asArray()) {
            const auto *info = muzaiten::native::getObject(value, "info");
            const auto *props = info != nullptr ? muzaiten::native::getObject(*info, "props") : nullptr;
            if (props == nullptr) {
                continue;
            }
            const std::string api = muzaiten::native::getString(*props, "device.api");
            if (api == "alsa" || api == "bluez5" || api == "v4l2" || api == "libcamera") {
                return true;
            }
        }
        return false;
    }

    nt::TempDir root_{"mz-graph-"};
    std::vector<nt::ScopedEnv> envGuards_;
    std::vector<pid_t> daemons_;
};

} // namespace nt
