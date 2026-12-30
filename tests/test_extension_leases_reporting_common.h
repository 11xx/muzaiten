#pragma once

#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "core/MediaRef.h"
#include "core/ThreadGuard.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionMediaResolver.h"
#include "extensions/ExtensionOutbox.h"
#include "extensions/ExtensionProcess.h"
#include "features/AudioFingerprint.h"
#include "mpris/MprisService.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "native/SqliteDb.h"
#include "native/ThreadPool.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "playback/HostStreamFetcher.h"
#include "playback/OpeningCache.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/ListenTracker.h"

#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <cassert>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
namespace nj = muzaiten::native;
namespace fs = std::filesystem;

namespace ext_leases_test {

inline std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline std::int64_t currentEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

inline std::string getEnvStr(const char *name)
{
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

inline bool isExecutableFile(const fs::path &path)
{
    std::error_code ec;
    return fs::is_regular_file(path, ec) && !ec && ::access(path.c_str(), X_OK) == 0;
}

inline std::string canonicalOrString(const fs::path &path)
{
    std::error_code ec;
    const auto c = fs::canonical(path, ec);
    return ec ? path.string() : c.string();
}

inline std::string e1bFixturePath()
{
    const std::string overridePath = getEnvStr("MUZAITEN_E1B_FIXTURE");
    return overridePath.empty()
        ? canonicalOrString(nt::executableDir() / "../../tests/fixtures/extension_e1b_fixture.py")
        : overridePath;
}

inline std::string v1FixturePath()
{
    const std::string overridePath = getEnvStr("MUZAITEN_EXTENSION_FIXTURE");
    return overridePath.empty()
        ? canonicalOrString(nt::executableDir() / "../../tests/fixtures/extension_fixture.py")
        : overridePath;
}

inline std::string secretsFixturePath()
{
    const std::string overridePath = getEnvStr("MUZAITEN_SECRETS_FIXTURE");
    return overridePath.empty()
        ? canonicalOrString(nt::executableDir() / "../../tests/fixtures/extension_secrets_fixture.py")
        : overridePath;
}

inline std::string trimAscii(std::string_view sv)
{
    std::size_t a = 0;
    std::size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

inline std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

inline bool containsCaseInsensitive(std::string_view hay, std::string_view needle)
{
    return toLowerAscii(hay).find(toLowerAscii(needle)) != std::string::npos;
}

inline std::string repeatStr(std::string_view s, std::size_t count)
{
    std::string out;
    out.reserve(s.size() * count);
    for (std::size_t i = 0; i < count; ++i) out.append(s);
    return out;
}

inline bool isValidCanonicalUuid(std::string_view s)
{
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else if (!std::isxdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    return true;
}

class FakeBackend final : public PlaybackBackend {
public:
    FakeBackend() = default;
    void setProfile(const PlaybackProfile &) override {}
    void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
    void play(const std::string &url) override
    {
        noteTransportRequest();
        m_current = url;
        m_hasSource = !url.empty();
        m_position = 0;
        playUrls.push_back(m_current);
        setState(State::Playing);
        positionChanged(0);
    }
    void loadPaused(const std::string &url) override
    {
        noteTransportRequest();
        m_current = url;
        m_hasSource = !url.empty();
        m_position = 0;
        playUrls.push_back(m_current);
        setState(State::Paused);
    }
    void prepareNext(const std::string &url) override
    {
        m_prepared = url;
    }
    void setServiceStreamInfo(const std::string &, const ServiceStreamInfo &info) override
    {
        if (allowServiceHandoff && info.readFinished) info.readFinished();
    }
    bool canArmServiceHandoff() const override { return allowServiceHandoff; }
    bool armServiceHandoff(std::uint64_t generation, std::uint64_t attempt) override
    {
        if (!allowServiceHandoff) return false;
        m_handoffArmed = true;
        m_armedGeneration = generation;
        m_armedAttempt = attempt;
        return true;
    }
    void withdrawServiceHandoff() override
    {
        m_handoffArmed = false;
        m_armedGeneration = 0;
        m_armedAttempt = 0;
    }
    void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
    {
        if (allowServiceHandoff) {
            m_preparedOpeningUrl = url;
            m_preparedOpeningKey = info.openingKey;
            if (info.readFinished) info.readFinished();
            if (!info.openingKey.empty()) serviceOpeningReady(info.openingKey);
        }
    }
    bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey) const override
    {
        return allowServiceHandoff && url == m_preparedOpeningUrl
            && (openingKey.empty() || openingKey == m_preparedOpeningKey);
    }
    void discardPreparedServiceOpening() override
    {
        m_preparedOpeningUrl.clear();
        m_preparedOpeningKey.clear();
    }
    void pause() override
    {
        if (m_hasSource) setState(State::Paused);
    }
    void resume() override
    {
        if (m_hasSource) setState(State::Playing);
    }
    void stop() override
    {
        noteTransportRequest();
        m_hasSource = false;
        m_current.clear();
        m_prepared.clear();
        m_position = 0;
        setState(State::Stopped);
    }
    void seek(std::int64_t positionMs) override
    {
        noteTransportRequest();
        m_position = std::max<std::int64_t>(0, positionMs);
        seeks.push_back(m_position);
        positionChanged(m_position);
    }
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return m_hasSource; }
    std::int64_t position() const override { return m_position; }
    std::int64_t duration() const override { return 180000; }

    void advancePosition(std::int64_t posMs)
    {
        m_position = posMs;
        positionChanged(posMs);
    }
    void triggerAboutToNeedNext() { aboutToNeedNext(); }
    void triggerFirstAudio() { firstAudioRendered(std::exchange(m_timingAttempt, 0)); }
    void triggerGaplessAdvance()
    {
        if (allowServiceHandoff && m_prepared.empty() && !m_preparedOpeningUrl.empty()) {
            m_current = m_preparedOpeningUrl;
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            m_handoffArmed = false;
        } else {
            m_current = m_prepared;
            m_prepared.clear();
        }
        preparedTrackStarted();
    }
    void triggerNaturalEnd() { finished(); }

    std::string m_current;
    std::string m_prepared;
    std::string m_preparedOpeningUrl;
    std::string m_preparedOpeningKey;
    std::vector<std::string> playUrls;
    std::vector<std::int64_t> seeks;
    State m_state = State::Stopped;
    bool m_hasSource = false;
    bool allowServiceHandoff = false;
    bool m_handoffArmed = false;
    std::uint64_t m_armedGeneration = 0;
    std::uint64_t m_armedAttempt = 0;
    std::int64_t m_position = 0;
    std::uint64_t m_timingAttempt = 0;

private:
    void setState(State next)
    {
        if (m_state == next) return;
        m_state = next;
        stateChanged(next);
    }
};

inline std::vector<nj::Json> readJsonl(const std::string &path)
{
    std::vector<nj::Json> rows;
    const auto data = nt::readFile(path);
    if (!data) return rows;
    std::size_t start = 0;
    while (start < data->size()) {
        const std::size_t nl = data->find('\n', start);
        const std::string_view line = (nl == std::string::npos)
            ? std::string_view(*data).substr(start)
            : std::string_view(*data).substr(start, nl - start);
        start = (nl == std::string::npos) ? data->size() : nl + 1;
        const std::string trimmed = trimAscii(line);
        if (trimmed.empty()) continue;
        if (const auto parsed = nj::parseJsonObject(trimmed); parsed) {
            rows.push_back(*parsed);
        } else {
            rows.push_back(nj::Json::object());
        }
    }
    return rows;
}

inline bool vecContains(const std::vector<std::string> &v, std::string_view needle)
{
    return std::ranges::find(v, needle) != v.end();
}

inline std::string readRawFile(const std::string &path)
{
    return nt::readFile(path).value_or(std::string{});
}

inline bool touchFile(const std::string &path, std::string_view data = {})
{
    std::error_code ec;
    const fs::path p(path);
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    return nt::writeFile(p, data);
}

struct SqlArg {
    enum class Kind { Null, Int, Double, Text, Blob };
    Kind kind = Kind::Null;
    std::int64_t i = 0;
    double d = 0.0;
    std::string s;

    SqlArg() = default;
    SqlArg(std::nullptr_t) {}
    SqlArg(int v) : kind(Kind::Int), i(v) {}
    SqlArg(std::int64_t v) : kind(Kind::Int), i(v) {}
    SqlArg(bool v) : kind(Kind::Int), i(v ? 1 : 0) {}
    SqlArg(double v) : kind(Kind::Double), d(v) {}
    SqlArg(const char *v) : kind(Kind::Text), s(v ? v : "") {}
    SqlArg(std::string v) : kind(Kind::Text), s(std::move(v)) {}
    SqlArg(std::string_view v) : kind(Kind::Text), s(v) {}

    static SqlArg blob(std::string bytes)
    {
        SqlArg a;
        a.kind = Kind::Blob;
        a.s = std::move(bytes);
        return a;
    }
};

struct SqlResult {
    bool valid = false;
    int colType = SQLITE_NULL;
    std::int64_t i = 0;
    double d = 0.0;
    std::string s;

    bool isValid() const { return valid; }
    int toInt() const { return static_cast<int>(i); }
    std::int64_t toInt64() const { return i; }
    std::string toString() const { return s; }
    std::string toBytes() const { return s; }
};

inline SqlResult outboxQuery(const std::string &path, const std::string &statement,
                      const std::vector<SqlArg> &arguments = {})
{
    SqlResult result;
    nj::SqliteOpenOptions opts;
    opts.busyTimeoutMs = 500;
    if (auto db = nj::SqliteDb::open(fs::path(path), opts)) {
        if (auto query = db->prepare(statement)) {
            int index = 1;
            for (const auto &arg : arguments) {
                switch (arg.kind) {
                case SqlArg::Kind::Null:
                    query->bindNull(index);
                    break;
                case SqlArg::Kind::Int:
                    query->bind(index, arg.i);
                    break;
                case SqlArg::Kind::Double:
                    query->bind(index, arg.d);
                    break;
                case SqlArg::Kind::Text:
                    query->bind(index, std::string_view(arg.s));
                    break;
                case SqlArg::Kind::Blob:
                    query->bindBlob(index, std::span<const std::uint8_t>(
                        reinterpret_cast<const std::uint8_t *>(arg.s.data()), arg.s.size()));
                    break;
                }
                ++index;
            }
            if (auto row = query->step(); row.has_value()) {
                if (*row) {
                    result.colType = sqlite3_column_type(query->raw(), 0);
                    switch (result.colType) {
                    case SQLITE_INTEGER:
                        result.valid = true;
                        result.i = query->columnInt64(0);
                        result.s = std::to_string(result.i);
                        break;
                    case SQLITE_FLOAT:
                        result.valid = true;
                        result.d = query->columnDouble(0);
                        break;
                    case SQLITE_BLOB: {
                        result.valid = true;
                        const auto *ptr = static_cast<const char *>(sqlite3_column_blob(query->raw(), 0));
                        const int len = sqlite3_column_bytes(query->raw(), 0);
                        result.s = ptr ? std::string(ptr, static_cast<std::size_t>(len)) : std::string();
                        break;
                    }
                    case SQLITE_TEXT: {
                        result.valid = true;
                        const auto *ptr = reinterpret_cast<const char *>(sqlite3_column_text(query->raw(), 0));
                        const int len = sqlite3_column_bytes(query->raw(), 0);
                        result.s = ptr ? std::string(ptr, static_cast<std::size_t>(len)) : std::string();
                        break;
                    }
                    case SQLITE_NULL:
                        result.valid = true;
                        break;
                    default:
                        result.valid = false;
                        break;
                    }
                } else {
                    result.valid = true;
                }
            }
        }
    }
    return result;
}

inline std::string selectedDatabase(const AppPaths::Profile &profile, const GenerationId &generation, const std::string &name)
{
    return (fs::path(profile.data) / "generations" / generation.text() / name).string();
}

class WitnessFault {
public:
    explicit WitnessFault(std::string database) : m_path(std::move(database) + ".accepted") {}
    ~WitnessFault() { if (m_blocked) restore(); }

    bool block()
    {
        std::error_code ec;
        fs::rename(m_path, m_path + ".saved", ec);
        if (ec) return false;
        m_blocked = true;
        fs::create_directory(m_path, ec);
        return !ec;
    }

    bool restore()
    {
        std::error_code ec;
        if (fs::is_directory(m_path, ec)) {
            fs::remove(m_path, ec);
            if (ec) return false;
        }
        fs::rename(m_path + ".saved", m_path, ec);
        if (ec) return false;
        m_blocked = false;
        return true;
    }

private:
    std::string m_path;
    bool m_blocked = false;
};

struct QueueReadBarrier {
    std::atomic_bool armed = false;
    std::atomic_bool blocked = false;
    std::counting_semaphore<> entered{0};
    std::counting_semaphore<> resume{0};
};

inline std::atomic<QueueReadBarrier *> queueReadBarrier{nullptr};

inline int holdQueueRead(unsigned event, void *, void *statement, void *)
{
    if (event != SQLITE_TRACE_STMT) return 0;
    auto *gate = queueReadBarrier.load();
    const auto *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
    if (gate && sql && std::string_view(sql).starts_with("SELECT playlist_rid FROM ops_queue_doc WHERE role='current'")
        && gate->armed.exchange(false)) {
        gate->blocked = true;
        gate->entered.release();
        (void)gate->resume.try_acquire_for(std::chrono::milliseconds(5000));
        gate->blocked = false;
    }
    return 0;
}

inline int traceQueueRead(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, holdQueueRead, nullptr);
}

struct HostFixture {
    nt::TempDir dir{"muzaiten-elr-"};
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.profileRoot = dir.path().string();
        paths.configRoot = filePath("config");
        paths.manifestDirs = {filePath("manifests")};
        paths.dataRoot = filePath("data");
        paths.stateRoot = filePath("state");
        paths.cacheRoot = filePath("cache");
        paths.outboxPath = filePath("extensions.sqlite");
        std::error_code ec;
        fs::create_directories(paths.manifestDirs.front(), ec);
        fs::create_directories(filePath("bin"), ec);
        fs::create_directories(paths.configRoot, ec);
    }
    ~HostFixture()
    {
        close();
        closeSettings();
    }

    std::string rootPath() const { return dir.path().string(); }
    std::string filePath(std::string_view rel) const { return (dir.path() / rel).string(); }

    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool r) { *flushed = r; });
            ok = nt::waitFor([flushed] { return flushed->has_value(); }, 5000) && flushed->value();
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            ok = nt::waitFor([stopped] { return *stopped; }, 5000) && ok;
        }
        settings.reset();
        return ok;
    }
    std::string stateDir(const std::string &id) const { return (fs::path(paths.stateRoot) / id).string(); }
    std::string cacheDir(const std::string &id) const { return (fs::path(paths.cacheRoot) / id).string(); }

    bool addE1b(const std::string &id, const std::string &fault = {},
                const std::vector<std::string> &required = {"actions", "media.resolve", "playback.report"},
                const std::vector<std::string> &optional = {"connections", "lease", "library.read", "library.command", "library.files"},
                const std::string &account = "acct-1",
                const nj::Json &streamingCapacity = nj::Json::object(), bool supportsPrefetch = true)
    {
        const std::string exe = filePath("bin/" + id + ".py");
        std::error_code ec;
        fs::remove(exe, ec);
        if (!nt::copyFile(e1bFixturePath(), exe)) return false;
        if (::chmod(exe.c_str(), 0700) != 0) return false;
        nj::Json args = nj::Json::array({"--id", id, "--account", account});
        if (!fault.empty()) { args.push_back("--fault"); args.push_back(fault); }
        nj::Json actions = nj::Json::array({
            nj::Json{{"id", "lib-read"}, {"label", "Read"}, {"placement", "extensions-menu"}, {"input", "none"}},
            nj::Json{{"id", "lib-command"}, {"label", "Cmd"}, {"placement", "extensions-menu"}, {"input", "none"}},
            nj::Json{{"id", "invalidate-lease"}, {"label", "Inv"}, {"placement", "extensions-menu"}, {"input", "none"}},
            nj::Json{{"id", "switch-account"}, {"label", "Switch"}, {"placement", "extensions-menu"}, {"input", "none"}},
            nj::Json{{"id", "crash"}, {"label", "Crash"}, {"placement", "extensions-menu"}, {"input", "none"}},
        });
        nj::Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "E1b Synthetic"},
            {"requires_features", nj::Json::array({"stream-transport"})},
            {"optional_features", supportsPrefetch ? nj::Json::array({"streaming-capacity", "prefetch"})
                                                   : nj::Json::array({"streaming-capacity"})},
            {"version", "1.0"}, {"executable", exe}, {"args", args},
            {"protocol_versions", nj::Json::array({1})}, {"capabilities", nj::toJsonStringArray(required)},
            {"optional_capabilities", nj::toJsonStringArray(optional)}, {"actions", actions},
        };
        if (streamingCapacity.is_object() && !streamingCapacity.empty()) {
            manifest["streaming_capacity"] = streamingCapacity;
        }
        return nt::writeFile(fs::path(paths.manifestDirs.front()) / (id + ".extension.json"), nj::dumpJson(manifest));
    }

    bool addV1RequiredOnly(const std::string &id)
    {
        const std::string exe = filePath("bin/" + id + ".py");
        std::error_code ec;
        fs::remove(exe, ec);
        if (!nt::copyFile(v1FixturePath(), exe)) return false;
        if (::chmod(exe.c_str(), 0700) != 0) return false;
        nj::Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "V1 Required Only"},
            {"version", "1.0"}, {"executable", exe}, {"args", nj::Json::array({"--id", id})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"actions", "media.resolve", "playback.report"})},
            {"actions", nj::Json::array({nj::Json{{"id", "fixture"}, {"label", "Fixture"},
                {"placement", "extensions-menu"}, {"input", "none"}}})},
        };
        return nt::writeFile(fs::path(paths.manifestDirs.front()) / (id + ".extension.json"), nj::dumpJson(manifest));
    }

    bool start(bool expectStorageReady = true)
    {
        if (!settings) settings = std::make_unique<SettingsStore>(filePath("settings.sqlite"));
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        if (!expectStorageReady) {
            return nt::waitFor([this] {
                return !nj::getString(
                    host->handleIpc("extensions-status", nj::Json::object()), "storage_error").empty();
            }, 5000);
        }
        return nt::waitFor([this] {
            return nj::getBool(
                host->handleIpc("extensions-status", nj::Json::object()), "storage_ready");
        }, 5000);
    }

    bool close(std::chrono::milliseconds budget = std::chrono::milliseconds(2000), bool *cleanOut = nullptr)
    {
        if (!host) return true;
        auto done = std::make_shared<std::optional<bool>>();
        host->shutdown(budget, [done](bool clean) { *done = clean; });
        const bool ok = nt::waitFor([done] { return done->has_value(); }, 5000);
        if (cleanOut && done->has_value()) *cleanOut = **done;
        host.reset();
        return ok;
    }

    bool enableAndConnect(const std::string &id, const std::vector<std::string> &grants)
    {
        if (!host->setEnabled(id, true, false, grants)) return false;
        if (!vecContains(grants, "connections")) return true;
        if (!nj::getBool(host->handleIpc("extensions-connect", nj::Json{{"id", id}}), "ok"))
            return false;
        return nt::waitFor([this, id] {
            for (const auto &st : host->extensions()) {
                if (st.id != id) continue;
                for (const auto &c : st.connections)
                    if (!c.retired && c.connected) return true;
            }
            return false;
        }, 5000);
    }

    std::optional<ExtensionConnectionStatus> activeConnection(const std::string &id) const
    {
        for (const auto &st : host->extensions()) {
            if (st.id != id) continue;
            for (const auto &c : st.connections)
                if (!c.retired && c.connected) return c;
        }
        return std::nullopt;
    }

    std::optional<ExtensionStatus> status(const std::string &id) const
    {
        for (const auto &st : host->extensions())
            if (st.id == id) return st;
        return std::nullopt;
    }

    std::optional<ExtensionStatus::State> stateOf(const std::string &id) const
    {
        const auto st = status(id);
        return st ? std::optional{st->state} : std::nullopt;
    }

    nj::Json callAction(const std::string &id, const std::string &action, const nj::Json &input)
    {
        auto result = std::make_shared<std::optional<Async::Result<ActionResult>>>();
        host->invokeAction(id, action, input, [result](Async::Result<ActionResult> r) { *result = std::move(r); });
        if (!nt::waitFor([result] { return result->has_value(); }, 5000)) return nj::Json::object();
        if (!(*result)->ok()) return nj::Json{{"action_error", (*result)->error.code}};
        return nj::parseJsonObject((*result)->value->message).value_or(nj::Json::object());
    }

    std::vector<nj::Json> outboxEvents(const std::string &id, bool unackedOnly = false) const
    {
        std::vector<nj::Json> rows;
        nj::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 500;
        if (auto db = nj::SqliteDb::open(fs::path(paths.outboxPath), opts)) {
            if (auto q = db->prepare(unackedOnly
                    ? "SELECT payload FROM events WHERE extension_id=? AND acked_ms IS NULL ORDER BY seq"
                    : "SELECT payload FROM events WHERE extension_id=? ORDER BY seq")) {
                q->bind(1, std::string_view(id));
                while (true) {
                    auto row = q->step();
                    if (!row || !*row) break;
                    const auto *ptr = static_cast<const char *>(sqlite3_column_blob(q->raw(), 0));
                    const int len = sqlite3_column_bytes(q->raw(), 0);
                    const std::string payload = ptr ? std::string(ptr, static_cast<std::size_t>(len)) : std::string();
                    rows.push_back(nj::parseJsonObject(payload).value_or(nj::Json::object()));
                }
            }
        }
        return rows;
    }
};

inline Track makeExtTrack(const std::string &extId, const std::string &item, const std::string &title = "Track",
                   const std::string &listing = {})
{
    Track t;
    t.path = MediaRef{extId, item}.toUri();
    t.title = title;
    t.artistName = "Synthetic Artist";
    t.albumTitle = "Synthetic Album";
    t.durationMs = 180000;
    t.extensionListingId = listing;
    return t;
}

} // namespace ext_leases_test

class ExtensionLeasesReportingTest final {
public:
    NT_SUITE(ExtensionLeasesReportingTest)
        NT_CASE(mediaResolveQualityPolicyAndPerTrackEntitlement)
        NT_DATA_CASE(renditionVerification)
        NT_CASE(streamModeContract)
        NT_CASE(speculativeCapacityAndPushback)
        NT_CASE(rejectedTimelyMediaResponseReleasesAllocatedLease)
        NT_CASE(leaseLifecycleReleaseInvalidateRevalidateAndLiveness)
        NT_CASE(acknowledgementsAndPlaybackFollowTheRecordedAccount)
        NT_CASE(qualityChangeCancelsWireResolveAndFencesPausedSource)
        NT_DATA_CASE(nativeDelayedServiceSource)
        NT_CASE(lateResolveReservesReleaseAtProcessLimit)
        NT_CASE(nativeAdvanceRequiresDurableStart)
        NT_CASE(refusedReportStoreIsUsedAgainOnceItAcceptsWrites)
        NT_CASE(nativeLoopbackDeliveryRefusesRedirects)
        NT_CASE(activeLoopbackLeaseSurvivesIdleTimeout)
        NT_CASE(loopbackGatewayRangeSeeking)
        NT_CASE(nativeShutdownCorrelatesAcceptedHistory)
        NT_CASE(selectedHistoryRecoversCommittedSessionCorrelation)
        NT_DATA_CASE(selectedHistoryOwnsTheListen)
        NT_CASE(connectionlessBarePlaybackCreatesFlaggableCoreRecording)
        NT_CASE(listingOwnershipEnforcesPublicManifestAndAccountScope)
        NT_CASE(outboxDurabilityLocalFailureStopsAdmissionUpstreamOutageContinues)
        NT_CASE(disableBehaviorAndBoundedShutdown)
        NT_CASE(libraryReadAndCommandTypedScopedAndIdempotent)
        NT_CASE(libraryReadRetiresQueuedAndRunningWork)
        NT_CASE(redactionReservedCapabilitiesAndV1Compatibility)
        NT_CASE(listenTrackerUpdateDurationShortensThreshold)
        NT_DATA_CASE(restoreAfterHelloTimeout)
        NT_CASE(coldStartScopedWaitsForSecrets)
        NT_CASE(coldStartQueuedRequestsKeepDeadlines)
        NT_CASE(mediaResolveParsesProvisionalArtworkFlag)
        NT_CASE(prospectiveGaplessStartWireMarkerAndSettlement)
        NT_CASE(armedPreparedHandleRefreshesBeforeExpiryKeepsGapless)
        NT_CASE(mediaResolverConfinesLocalFileUrls)
    NT_END_SUITE()

    void initTestCase();
    void mediaResolveQualityPolicyAndPerTrackEntitlement();
    void renditionVerification_data();
    void renditionVerification();
    void streamModeContract();
    void speculativeCapacityAndPushback();
    void rejectedTimelyMediaResponseReleasesAllocatedLease();
    void leaseLifecycleReleaseInvalidateRevalidateAndLiveness();
    void acknowledgementsAndPlaybackFollowTheRecordedAccount();
    void qualityChangeCancelsWireResolveAndFencesPausedSource();
    void nativeDelayedServiceSource_data();
    void nativeDelayedServiceSource();
    void lateResolveReservesReleaseAtProcessLimit();
    void nativeAdvanceRequiresDurableStart();
    void refusedReportStoreIsUsedAgainOnceItAcceptsWrites();
    void nativeLoopbackDeliveryRefusesRedirects();
    void activeLoopbackLeaseSurvivesIdleTimeout();
    void loopbackGatewayRangeSeeking();
    void nativeShutdownCorrelatesAcceptedHistory();
    void selectedHistoryRecoversCommittedSessionCorrelation();
    void selectedHistoryOwnsTheListen_data();
    void selectedHistoryOwnsTheListen();
    void connectionlessBarePlaybackCreatesFlaggableCoreRecording();
    void listingOwnershipEnforcesPublicManifestAndAccountScope();
    void outboxDurabilityLocalFailureStopsAdmissionUpstreamOutageContinues();
    void disableBehaviorAndBoundedShutdown();
    void libraryReadAndCommandTypedScopedAndIdempotent();
    void libraryReadRetiresQueuedAndRunningWork();
    void redactionReservedCapabilitiesAndV1Compatibility();
    void listenTrackerUpdateDurationShortensThreshold();
    void restoreAfterHelloTimeout_data();
    void restoreAfterHelloTimeout();
    void coldStartScopedWaitsForSecrets();
    void coldStartQueuedRequestsKeepDeadlines();
    void mediaResolveParsesProvisionalArtworkFlag();
    void prospectiveGaplessStartWireMarkerAndSettlement();
    void armedPreparedHandleRefreshesBeforeExpiryKeepsGapless();
    void mediaResolverConfinesLocalFileUrls();
};
