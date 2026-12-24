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

namespace {

std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t currentEpochSecs()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string getEnvStr(const char *name)
{
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

bool isExecutableFile(const fs::path &path)
{
    std::error_code ec;
    return fs::is_regular_file(path, ec) && !ec && ::access(path.c_str(), X_OK) == 0;
}

std::string canonicalOrString(const fs::path &path)
{
    std::error_code ec;
    const auto c = fs::canonical(path, ec);
    return ec ? path.string() : c.string();
}

std::string e1bFixturePath()
{
    const std::string overridePath = getEnvStr("MUZAITEN_E1B_FIXTURE");
    return overridePath.empty()
        ? canonicalOrString(nt::executableDir() / "../../tests/fixtures/extension_e1b_fixture.py")
        : overridePath;
}

std::string v1FixturePath()
{
    const std::string overridePath = getEnvStr("MUZAITEN_EXTENSION_FIXTURE");
    return overridePath.empty()
        ? canonicalOrString(nt::executableDir() / "../../tests/fixtures/extension_fixture.py")
        : overridePath;
}

std::string secretsFixturePath()
{
    const std::string overridePath = getEnvStr("MUZAITEN_SECRETS_FIXTURE");
    return overridePath.empty()
        ? canonicalOrString(nt::executableDir() / "../../tests/fixtures/extension_secrets_fixture.py")
        : overridePath;
}

std::string trimAscii(std::string_view sv)
{
    std::size_t a = 0;
    std::size_t b = sv.size();
    while (a < b && std::isspace(static_cast<unsigned char>(sv[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1]))) --b;
    return std::string(sv.substr(a, b - a));
}

std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char &c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool containsCaseInsensitive(std::string_view hay, std::string_view needle)
{
    return toLowerAscii(hay).find(toLowerAscii(needle)) != std::string::npos;
}

std::string repeatStr(std::string_view s, std::size_t count)
{
    std::string out;
    out.reserve(s.size() * count);
    for (std::size_t i = 0; i < count; ++i) out.append(s);
    return out;
}

bool isValidCanonicalUuid(std::string_view s)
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

std::vector<nj::Json> readJsonl(const std::string &path)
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

bool vecContains(const std::vector<std::string> &v, std::string_view needle)
{
    return std::ranges::find(v, needle) != v.end();
}

std::string readRawFile(const std::string &path)
{
    return nt::readFile(path).value_or(std::string{});
}

bool touchFile(const std::string &path, std::string_view data = {})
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

SqlResult outboxQuery(const std::string &path, const std::string &statement,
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

std::string selectedDatabase(const AppPaths::Profile &profile, const GenerationId &generation, const std::string &name)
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

std::atomic<QueueReadBarrier *> queueReadBarrier{nullptr};

int holdQueueRead(unsigned event, void *, void *statement, void *)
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

int traceQueueRead(sqlite3 *db, char **, const sqlite3_api_routines *)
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

Track makeExtTrack(const std::string &extId, const std::string &item, const std::string &title = "Track",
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

} // namespace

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
    void coldStartScopedWaitsForSecrets();
    void coldStartQueuedRequestsKeepDeadlines();
    void mediaResolveParsesProvisionalArtworkFlag();
    void prospectiveGaplessStartWireMarkerAndSettlement();
    void armedPreparedHandleRefreshesBeforeExpiryKeepsGapless();
    void mediaResolverConfinesLocalFileUrls();
};

void ExtensionLeasesReportingTest::initTestCase()
{
    ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
    NT_VERIFY2(isExecutableFile(e1bFixturePath()), e1bFixturePath().c_str());
    NT_VERIFY2(isExecutableFile(v1FixturePath()), v1FixturePath().c_str());
}

void ExtensionLeasesReportingTest::mediaResolveQualityPolicyAndPerTrackEntitlement()
{
    const std::string id = "example.e1b";
    const std::string dishonestId = "example.strictlie";
    const std::string badUrlId = "example.badurl";
    const std::string shortTtlId = "example.shortttl";
    const std::string badCtxId = "example.badctx";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.addE1b(dishonestId, "strict-lie"));
    NT_VERIFY(fx.addE1b(badUrlId, "bad-url"));
    NT_VERIFY(fx.addE1b(shortTtlId, "short-ttl"));
    NT_VERIFY(fx.addE1b(badCtxId, "url-in-context"));
    NT_VERIFY(fx.start());
    const std::vector<std::string> grants{"connections", "lease"};
    NT_VERIFY(fx.enableAndConnect(id, grants));
    NT_VERIFY(fx.enableAndConnect(dishonestId, grants));
    NT_VERIFY(fx.enableAndConnect(badUrlId, grants));
    NT_VERIFY(fx.enableAndConnect(shortTtlId, grants));
    NT_VERIFY(fx.enableAndConnect(badCtxId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // 1. BestAvailable policy with 24/96 requested on a track whose album advertises hi-res
    //    but whose own entitlement is 16/44.1: resolves with actual 16/44.1 (never album quality).
    QualityPolicy bestPolicy;
    bestPolicy.mode = QualityPolicy::Mode::BestAvailable;
    bestPolicy.requested = {.codec = "flac", .bitDepth = 24, .sampleRateHz = 96000, .channels = 2};
    player.setQualityPolicy(bestPolicy);

    const std::string listingId = TypeId::mint("listing").format();
    player.resetQueue({makeExtTrack(id, "track-cd-on-hires-album", "CD Track on HiRes Album", listingId)});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));

    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 16);
    NT_COMPARE(player.activeSource().actualRendition.sampleRateHz, 44100);
    NT_COMPARE(player.activeSource().requestedRendition.bitDepth, 24);
    NT_VERIFY(player.activeSource().lease.valid());
    NT_VERIFY(!player.activeSource().connectionId.empty());
    NT_COMPARE(player.currentTrack().extensionArtworkRef, "art-ref-track-cd-on-hires-album");
    NT_COMPARE(player.currentTrack().sourceAttribution, "Synthetic Provider Label");
    NT_COMPARE(player.currentTrack().extensionListingId, listingId);

    // Verify wire request carried occurrence, listing, connection, purpose=play, policy.
    const auto resolves = readJsonl((fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string());
    NT_VERIFY(!resolves.empty());
    NT_COMPARE(nj::getString(resolves.back(), "purpose"), "play");
    NT_COMPARE(nj::getString(resolves.back(), "occurrence"), player.currentOccurrenceId());
    NT_COMPARE(nj::getString(resolves.back(), "listing"), listingId);
    NT_VERIFY(!nj::getString(resolves.back(), "connection").empty());

    // 2. Strict policy requesting 24-bit on 16-bit track refuses with rendition_unavailable
    //    and records terminal resolve_failed event into the outbox.
    player.stop();
    QualityPolicy strict24;
    strict24.mode = QualityPolicy::Mode::Strict;
    strict24.requested = {.codec = "flac", .bitDepth = 24, .sampleRateHz = 96000, .channels = 2};
    player.setQualityPolicy(strict24);
    nt::SignalSpy skipped(player.trackStartSkipped);
    player.resetQueue({makeExtTrack(id, "track-cd-on-hires-album", "CD Only")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return skipped.count() >= 1; }, 5000));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &ev : fx.outboxEvents(id)) {
            if (nj::getString(ev, "reason") == "resolve_failed"
                && nj::getString(ev, "error") == "rendition_unavailable")
                return true;
        }
        return false;
    }, 5000));

    // 3. Strict 24/96 succeeds on genuinely entitled hi-res track.
    player.resetQueue({makeExtTrack(id, "track-hires", "True HiRes")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 24);
    NT_COMPARE(player.activeSource().actualRendition.sampleRateHz, 96000);

    // 4. Negative control: dishonest helper returns 16-bit under Strict 24-bit -> host refuses!
    player.stop();
    auto dishonestResult = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    Track dishonestTrack = makeExtTrack(dishonestId, "track-cd-on-hires-album");
    dishonestTrack.queueOccurrenceId = TypeId::mint("occurrence").format();
    fx.host->resolver().resolve(dishonestTrack, ResolvePurpose::Play, strict24,
        [dishonestResult](Async::Result<PlayableSource> r) { *dishonestResult = std::move(r); });
    NT_VERIFY(nt::waitFor([dishonestResult] { return dishonestResult->has_value(); }, 5000));
    NT_VERIFY(!(*dishonestResult)->ok());
    NT_COMPARE((*dishonestResult)->error.code, std::string("rendition_unavailable"));

    // 5. Loopback-gateway delivery accepted; bad non-loopback HTTP, short TTL, and URL-in-context rejected.
    auto resolveDirect = [&](const std::string &ext, const std::string &item) -> std::optional<Async::Result<PlayableSource>> {
        auto out = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track t = makeExtTrack(ext, item);
        t.queueOccurrenceId = TypeId::mint("occurrence").format();
        fx.host->resolver().resolve(t, ResolvePurpose::Play, QualityPolicy{},
            [out](Async::Result<PlayableSource> r) { *out = std::move(r); });
        if (!nt::waitFor([out] { return out->has_value(); }, 5000)) return std::nullopt;
        return *out;
    };
    const auto gw = resolveDirect(id, "track-gateway");
    NT_VERIFY(gw.has_value() && gw->ok());
    NT_COMPARE(gw->value->deliveryKind, "loopback-gateway");
    if (gw->value->lease.valid()) fx.host->resolver().releaseLease(gw->value->lease);

    const auto badUrlRes = resolveDirect(badUrlId, "any");
    NT_VERIFY(badUrlRes.has_value() && !badUrlRes->ok());
    const auto shortTtlRes = resolveDirect(shortTtlId, "any");
    NT_VERIFY(shortTtlRes.has_value() && !shortTtlRes->ok());
    const auto badCtxRes = resolveDirect(badCtxId, "any");
    NT_VERIFY(badCtxRes.has_value() && !badCtxRes->ok());
}

void ExtensionLeasesReportingTest::renditionVerification_data()
{
    const nj::Json empty = nj::Json::object();
    const nj::Json opus{{"codec", "opus"}, {"bitrate_kbps", 256}};
    const std::optional<nj::Json> absent = std::nullopt;
    const std::string invalid = "invalid_media_handle";
    const std::string unavailable = "rendition_unavailable";
    nt::addRow("best-unverified", std::optional<nj::Json>{nj::Json(false)}, empty, empty, false, std::string{});
    nt::addRow("best-unverified-partial", std::optional<nj::Json>{nj::Json(false)}, empty, nj::Json{{"codec", "opus"}}, false, std::string{});
    nt::addRow("best-verified", std::optional<nj::Json>{nj::Json(true)}, opus, opus, false, std::string{});
    nt::addRow("best-absent", absent, opus, opus, false, std::string{});
    nt::addRow("strict-empty", std::optional<nj::Json>{nj::Json(false)}, empty, empty, true, unavailable);
    nt::addRow("strict-matching", std::optional<nj::Json>{nj::Json(false)}, opus, opus, true, unavailable);
    nt::addRow("strict-verified", std::optional<nj::Json>{nj::Json(true)}, opus, opus, true, std::string{});
    nt::addRow("strict-absent", absent, empty, opus, true, std::string{});
    for (const auto &[name, value] : {std::pair<const char *, nj::Json>{"null", nj::Json(nullptr)},
                                      std::pair<const char *, nj::Json>{"number", nj::Json(1)},
                                      std::pair<const char *, nj::Json>{"string", nj::Json("false")}}) {
        nt::addRow(name, std::optional<nj::Json>{value}, empty, empty, false, invalid);
    }
    for (const auto &[name, value] : {std::pair<const char *, nj::Json>{"zero", nj::Json(0)},
                                      std::pair<const char *, nj::Json>{"null", nj::Json(nullptr)}}) {
        const nj::Json bad{{"bitrate_kbps", value}};
        nt::addRow(std::string("actual-bitrate-") + name, std::optional<nj::Json>{nj::Json(false)}, bad, empty, false, invalid);
        nt::addRow(std::string("format-bitrate-") + name, std::optional<nj::Json>{nj::Json(false)}, opus, bad, false, invalid);
    }
}

void ExtensionLeasesReportingTest::renditionVerification()
{
    const auto [verified, actual, format, strict, errorCode] =
        nt::fetch<std::optional<nj::Json>, nj::Json, nj::Json, bool, std::string>();
    Track track = makeExtTrack("example.quality", "fixture-song");
    track.queueOccurrenceId = "fixture-occurrence";
    const QualityPolicy policy{strict ? QualityPolicy::Mode::Strict : QualityPolicy::Mode::BestAvailable,
                               {.codec = "opus", .bitrateKbps = 256}};
    nj::Json rendition{{"requested", policy.requested.toJson()}, {"actual", actual}};
    if (verified.has_value()) rendition["verified"] = *verified;
    const nj::Json handle{{"url", "http://127.0.0.1/stream"}, {"ttl_ms", 600000},
                             {"report_context", nj::Json::object()}, {"format", format}};
    const nj::Json reply{{"rendition", rendition}, {"handle", handle},
                            {"occurrence", track.queueOccurrenceId}, {"lease", "fixture-lease"}};
    std::vector<MediaLease> registered, released;
    ExtensionMediaHooks hooks;
    hooks.hasLeaseGrant = [](const std::string &) { return true; };
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        done({1, 0, Async::Status::Ok, reply, {}});
        return 1;
    };
    hooks.registerLease = [&](const MediaLease &lease) { registered.push_back(lease); return true; };
    hooks.releaseLease = [&](const MediaLease &lease) { released.push_back(lease); };
    ExtensionMediaResolver resolver(std::move(hooks));
    Async::Result<PlayableSource> result;
    resolver.resolve(track, ResolvePurpose::Play, policy, [&](auto r) { result = std::move(r); });
    NT_COMPARE(result.error.code, errorCode);
    if (!errorCode.empty()) {
        NT_VERIFY(!result.ok());
        NT_VERIFY(registered.empty());
        NT_COMPARE(released.size(), std::size_t{1});
        NT_COMPARE(released.front().leaseId, std::string("fixture-lease"));
        NT_COMPARE(released.front().occurrenceId, track.queueOccurrenceId);
        if (errorCode == "rendition_unavailable")
            NT_VERIFY2(containsCaseInsensitive(result.error.message, "unverified"),
                       result.error.message.c_str());
        return;
    }
    NT_VERIFY(result.ok());
    NT_COMPARE(registered.size(), std::size_t{1});
    NT_COMPARE(registered.front(), result.value->lease);
    NT_COMPARE(result.value->actualRendition.toJson(), actual.empty() ? format : actual);
    NT_COMPARE(result.value->renditionVerified, verified ? nj::getBool(*verified) : std::nullopt);
    NT_VERIFY(released.empty());
}

void ExtensionLeasesReportingTest::streamModeContract()
{
    Track track = makeExtTrack("example.stream", "fixture-song");
    track.queueOccurrenceId = "stream-occurrence";
    const auto expiry = currentEpochMs() + 600000;
    nj::Json handle{{"url", "http://127.0.0.1/stream"},
                       {"expires_at_ms", expiry}, {"report_context", nj::Json::object()}};
    nj::Json sent;
    ExtensionMediaHooks hooks;
    hooks.request = [&](std::string, std::string, muzaiten::native::Json params, auto done, std::uint64_t) {
        sent = (params);
        done({1, 0, Async::Status::Ok, (nj::Json{{"handle", handle}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const auto resolve = [&](ResolvePurpose purpose) {
        Async::Result<PlayableSource> result;
        resolver.resolve(track, purpose, QualityPolicy{}, [&](auto value) { result = std::move(value); });
        return result;
    };

    auto result = resolve(ResolvePurpose::Play);
    NT_VERIFY(result.ok());
    NT_COMPARE(result.value->representation.mode, StreamRepresentation::Mode::Sequential);
    NT_VERIFY(!result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v1\"", {}));

    handle["stream_mode"] = "ranged";
    handle["content_length"] = 8;
    result = resolve(ResolvePurpose::Play);
    NT_COMPARE(result.error.code, std::string("invalid_media_handle"));
    handle["etag"] = "\"v1\"";
    result = resolve(ResolvePurpose::Play);
    NT_VERIFY(result.ok());
    const auto &representation = result.value->representation;
    NT_COMPARE(representation.mode, StreamRepresentation::Mode::Ranged);
    NT_VERIFY(representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v1\"", {}));
    NT_VERIFY(!representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v2\"", {}));
    NT_VERIFY(!representation.acceptsContinuation(4, 206, "bytes 4-7/9", "\"v1\"", {}));
    NT_VERIFY(!representation.acceptsContinuation(4, 200, "bytes 4-7/8", "\"v1\"", {}));

    handle["etag"] = "W/\"weak\"";
    result = resolve(ResolvePurpose::Play);
    NT_COMPARE(result.error.code, "invalid_media_handle");

    handle.erase("etag");
    handle["representation_id"] = "fixture-identity";
    result = resolve(ResolvePurpose::Play);
    NT_VERIFY(result.ok());
    NT_VERIFY(result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", {}, "fixture-identity"));
    NT_VERIFY(!result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", {}, "other"));

    handle.erase("representation_id");
    handle.erase("content_length");
    handle["stream_mode"] = "sequential";
    result = resolve(ResolvePurpose::Prefetch);
    NT_VERIFY(result.ok());
    NT_COMPARE(nj::getString(sent, "purpose"), "prefetch");
    NT_COMPARE(nj::getInt(sent, "prefetch_depth"), 0);
}

void ExtensionLeasesReportingTest::speculativeCapacityAndPushback()
{
    const nj::Json cap{{"peak_live_leases", 1}, {"concurrent_reads", 2},
                          {"min_speculative_resolve_interval_ms", 0}, {"max_prefetch_depth", 1}};
    std::int64_t now = 100000;
    HostFixture fx;
    fx.timing.monotonicClock = [&] { return now; };
    NT_VERIFY(fx.dir.isValid());
    const std::string ordinary = "example.speculative";
    const std::string multi = "example.multistream";
    auto multiCapacity = cap;
    multiCapacity["peak_live_leases"] = 2;
    NT_VERIFY(fx.addE1b(multi, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-3", multiCapacity));
    const std::string pushback = "example.pushback";
    NT_VERIFY(fx.addE1b(ordinary, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-1", cap));
    NT_VERIFY(fx.addE1b(pushback, "prefetch-pushback",
                      {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-2", cap));
    const std::string onDemand = "example.on-demand";
    NT_VERIFY(fx.addE1b(onDemand, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-3", cap, false));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(onDemand, {"lease", "connections"}));
    NT_VERIFY(fx.enableAndConnect(ordinary, {"connections", "lease"}));
    NT_VERIFY(fx.enableAndConnect(pushback, {"connections", "lease"}));
    NT_VERIFY(fx.enableAndConnect(multi, {"connections", "lease"}));
    const auto status = fx.status(ordinary);
    NT_VERIFY(status.has_value());
    NT_COMPARE(status->streamingCapacity.peakLiveLeases, 1);
    NT_COMPARE(nj::getInt(nj::getObjectOrEmpty(extensionStatusJson(*status), "streaming_capacity"), "max_prefetch_depth"), 1);

    const auto resolve = [&](const std::string &id, ResolvePurpose purpose, std::string occurrence) {
        auto result = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track track = makeExtTrack(id, "speculative-song");
        track.queueOccurrenceId = occurrence;
        fx.host->resolver().resolve(track, purpose, QualityPolicy{},
            [result](auto reply) { *result = std::move(reply); });
        if (!nt::waitFor([result] { return result->has_value(); }, 5000)) {
            NT_RECORD_FAILURE("Speculative resolve did not finish");
            return std::optional<Async::Result<PlayableSource>>{};
        }
        return *result;
    };
    auto skipped = resolve(onDemand, ResolvePurpose::Prefetch, "occ-off");
    NT_VERIFY(skipped.has_value());
    NT_COMPARE(skipped->error.code, "prefetch_declined");
    const auto wire = (fs::path(fx.stateDir(onDemand)) / ("resolves.jsonl")).string();
    NT_VERIFY(readJsonl(wire).empty());
    auto played = resolve(onDemand, ResolvePurpose::Play, "occ-play");
    NT_VERIFY(played.has_value() && played->ok());
    NT_COMPARE(readJsonl(wire).size(), 1);

    auto first = resolve(ordinary, ResolvePurpose::Prefetch, "occ-one");
    NT_VERIFY(first.has_value());
    NT_VERIFY(first->ok());
    auto excess = resolve(ordinary, ResolvePurpose::Prefetch, "occ-two");
    NT_VERIFY(excess.has_value());
    NT_COMPARE(excess->error.code, "capacity_exhausted");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(ordinary)) / ("resolves.jsonl")).string()).size(), 1);
    auto play = resolve(ordinary, ResolvePurpose::Play, "occ-three");
    NT_VERIFY(play.has_value());
    NT_VERIFY(play->ok());
    NT_TRY_COMPARE(readJsonl((fs::path(fx.stateDir(ordinary)) / ("lease_releases.jsonl")).string()).size(), 1);
    fx.host->resolver().releaseLease(play->value->lease);

    auto prepared = resolve(multi, ResolvePurpose::PrepareNext, "promoted");
    NT_VERIFY(prepared && prepared->ok());
    auto &resolver = fx.host->resolver();
    const auto adoptedRead = resolver.beginRead(*prepared->value, true);
    NT_VERIFY(adoptedRead);
    NT_VERIFY(resolver.promoteSource(*prepared->value));
    NT_VERIFY(!prepared->value->lease.speculative);
    auto read = resolver.beginRead(*prepared->value, true);
    NT_VERIFY(read);
    resolver.endRead(multi, *adoptedRead);
    auto nextPlay = resolve(multi, ResolvePurpose::Play, "other-occurrence");
    NT_VERIFY(nextPlay && nextPlay->ok());
    NT_VERIFY(resolver.sourceIsCurrent(*prepared->value));
    const auto playingRead = resolver.beginRead(*nextPlay->value, false);
    NT_VERIFY(playingRead);
    NT_VERIFY(!resolver.beginRead(*prepared->value, true));
    resolver.endRead(multi, *playingRead);
    NT_VERIFY(!resolver.beginRead(*prepared->value, true));
    resolver.endRead(multi, *read);
    const auto reopened = resolver.beginRead(*prepared->value, true);
    NT_VERIFY(reopened);
    resolver.endRead(multi, *reopened);
    resolver.releaseLease(prepared->value->lease);
    resolver.releaseLease(nextPlay->value->lease);

    // The foreground resolve owns a prospective lease before its wire reply.
    auto foreground = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    Track prospective = makeExtTrack(ordinary, "speculative-song");
    prospective.queueOccurrenceId = "prospective";
    resolver.resolve(prospective, ResolvePurpose::Play, QualityPolicy{},
                     [foreground](auto result) { *foreground = std::move(result); });
    const auto denied = resolve(ordinary, ResolvePurpose::PrepareNext, "while-resolving");
    NT_VERIFY(denied);
    NT_COMPARE(denied->error.code, "capacity_exhausted");
    NT_TRY_VERIFY(foreground->has_value());
    NT_VERIFY((*foreground)->ok());
    resolver.releaseLease((*foreground)->value->lease);

    auto declined = resolve(pushback, ResolvePurpose::Prefetch, "occ-four");
    NT_VERIFY(declined.has_value());
    NT_COMPARE(declined->error.code, "capacity_exhausted");
    auto suppressed = resolve(pushback, ResolvePurpose::Prefetch, "occ-five");
    NT_VERIFY(suppressed.has_value());
    NT_COMPARE(suppressed->error.code, "prefetch_declined");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 1);
    now += 60001;
    auto withoutHint = resolve(pushback, ResolvePurpose::Prefetch, "no-hint");
    NT_VERIFY(withoutHint);
    NT_COMPARE(withoutHint->error.code, "prefetch_declined");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 2);
    now += 60001;
    auto stillDeclined = resolve(pushback, ResolvePurpose::Prefetch, "still-declined");
    NT_VERIFY(stillDeclined);
    NT_COMPARE(stillDeclined->error.code, "prefetch_declined");
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 2);
    auto recovered = resolve(pushback, ResolvePurpose::Play, "occ-six");
    NT_VERIFY(recovered.has_value());
    NT_VERIFY(recovered->ok());
    NT_COMPARE(readJsonl((fs::path(fx.stateDir(pushback)) / ("resolves.jsonl")).string()).size(), 3);
    fx.host->resolver().releaseLease(recovered->value->lease);

    // Fill the ordinary wire slots, then leave the speculative cancel unacknowledged.
    Track held = makeExtTrack(ordinary, "held-prepare");
    held.queueOccurrenceId = "held";
    auto canceled = std::make_shared<bool>(false);
    resolver.resolve(held, ResolvePurpose::PrepareNext, QualityPolicy{},
                     [canceled](auto result) { *canceled = result.status == Async::Status::Canceled; });
    const fs::path state(fx.stateDir(ordinary));
    NT_TRY_COMPARE(nj::getString(readJsonl((state / "resolves.jsonl").string()).back(), "item"), "held-prepare");
    for (int i = 0; i < 14; ++i)
        fx.host->invokeAction(ordinary, "lib-read", muzaiten::native::Json{{"hold_transport", true}}, [](auto) {});
    NT_TRY_COMPARE(readJsonl((state / "held-actions.jsonl").string()).size(), 14);
    NT_COMPARE(nj::getString(fx.callAction(ordinary, "lib-read", {{"hold_transport", true}}), "action_error"),
             "extension_busy");
    const auto priorityPlay = resolve(ordinary, ResolvePurpose::Play, "foreground-at-capacity");
    NT_VERIFY(*canceled);
    NT_VERIFY(priorityPlay && priorityPlay->ok());
    NT_COMPARE(nj::getString(readJsonl((state / "resolves.jsonl").string()).back(), "occurrence"),
             "foreground-at-capacity");

    auto pendingRelease = resolve(multi, ResolvePurpose::PrepareNext, "cleanup-at-capacity");
    NT_VERIFY(pendingRelease && pendingRelease->ok());
    const fs::path multiState(fx.stateDir(multi));
    for (int i = 0; i < 14; ++i)
        fx.host->invokeAction(multi, "lib-read", muzaiten::native::Json{{"hold_transport", true}}, [](auto) {});
    NT_TRY_COMPARE(readJsonl((multiState / "held-actions.jsonl").string()).size(), 14);
    auto afterCleanup = resolve(multi, ResolvePurpose::Play, "play-during-release");
    NT_VERIFY(afterCleanup && afterCleanup->ok());
    NT_COMPARE(nj::getString(readJsonl((multiState / "lease_releases.jsonl").string()).back(), "lease"),
             pendingRelease->value->lease.leaseId);
}

void ExtensionLeasesReportingTest::rejectedTimelyMediaResponseReleasesAllocatedLease()
{
    const std::string missingOccId = "example.missingocc";
    const std::string mismatchedOccId = "example.mismatchedocc";
    const std::string missingConnId = "example.missingconn";
    const std::string collideId = "example.collide";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(missingOccId, "missing-occurrence"));
    NT_VERIFY(fx.addE1b(mismatchedOccId, "mismatched-occurrence"));
    NT_VERIFY(fx.addE1b(missingConnId, "missing-connection"));
    NT_VERIFY(fx.addE1b(collideId));
    NT_VERIFY(fx.start());

    const std::vector<std::string> grants{"connections", "lease"};
    NT_VERIFY(fx.enableAndConnect(missingOccId, grants));
    NT_VERIFY(fx.enableAndConnect(mismatchedOccId, grants));
    NT_VERIFY(fx.enableAndConnect(missingConnId, grants));
    NT_VERIFY(fx.enableAndConnect(collideId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    const auto verifyRejectedAndReleased = [&](const std::string &extId, const std::string &expectedError) {
        const auto conn = fx.activeConnection(extId);
        NT_VERIFY(conn.has_value());

        // 1. Direct resolver call: rejected AND allocated lease released with
        //    the original request's occurrence and connection scope.
        auto directResult = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track directTrack = makeExtTrack(extId, "item-direct");
        directTrack.queueOccurrenceId = TypeId::mint("occurrence").format();
        fx.host->resolver().resolve(directTrack, ResolvePurpose::Play, QualityPolicy{},
            [directResult](Async::Result<PlayableSource> r) { *directResult = std::move(r); });
        NT_VERIFY(nt::waitFor([directResult] { return directResult->has_value(); }, 5000));
        NT_VERIFY(!(*directResult)->ok());
        NT_COMPARE((*directResult)->error.code, expectedError);

        const std::string releasesPath = (fs::path(fx.stateDir(extId)) / ("lease_releases.jsonl")).string();
        NT_VERIFY(nt::waitFor([&] { return readJsonl(releasesPath).size() >= 1; }, 5000));
        const auto directRelease = readJsonl(releasesPath).front();
        NT_COMPARE(nj::getString(directRelease, "lease"), "lease-1");
        NT_COMPARE(nj::getString(directRelease, "occurrence"), directTrack.queueOccurrenceId);
        NT_COMPARE(ExtensionConnectionRef::read((directRelease)), std::optional{conn->ref});

        // 2. End-to-end PlayerCore playback: playback is rejected and the
        //    allocated lease is still released in the helper.
        nt::SignalSpy skipped(player.trackStartSkipped);
        player.resetQueue({makeExtTrack(extId, "item-play", "Rejected Track")});
        const std::string playOccurrence = player.queue().front().queueOccurrenceId;
        NT_VERIFY(!playOccurrence.empty());
        player.playAt(0);
        NT_VERIFY(nt::waitFor([&] { return skipped.count() >= 1; }, 5000));
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(backend->playUrls.empty());
        NT_VERIFY(!player.activeSource().lease.valid());

        NT_VERIFY(nt::waitFor([&] { return readJsonl(releasesPath).size() >= 2; }, 5000));
        const auto playRelease = readJsonl(releasesPath).at(1);
        NT_COMPARE(nj::getString(playRelease, "lease"), "lease-2");
        NT_COMPARE(nj::getString(playRelease, "occurrence"), playOccurrence);
        NT_COMPARE(ExtensionConnectionRef::read((playRelease)), std::optional{conn->ref});
    };

    verifyRejectedAndReleased(missingOccId, "invalid_media_handle");
    verifyRejectedAndReleased(mismatchedOccId, "invalid_media_handle");
    verifyRejectedAndReleased(missingConnId, "stale_connection");

    // 3. Live-token collision guard: a malformed reply for occurrence B that
    //    repeats a lease token held by live occurrence A (including missing
    //    connection scope, missing occurrence, or mismatched occurrence) must
    //    never release A's allocation in the helper or host lease table, and a
    //    wrong-connection-generation releaseLease call must also leave A live.
    Track trackA = makeExtTrack(collideId, "item-live-a");
    trackA.queueOccurrenceId = TypeId::mint("occurrence").format();
    auto resA = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    fx.host->resolver().resolve(trackA, ResolvePurpose::Play, QualityPolicy{},
        [resA](Async::Result<PlayableSource> r) { *resA = std::move(r); });
    NT_VERIFY(nt::waitFor([resA] { return resA->has_value(); }, 5000));
    NT_VERIFY((*resA)->ok());
    const PlayableSource sourceA = *(*resA)->value;
    NT_COMPARE(sourceA.lease.leaseId, std::string("lease-1"));
    NT_VERIFY(fx.host->resolver().sourceIsCurrent(sourceA));

    const auto expectRejectedCollision = [&](const std::string &item, const std::string &expectedCode) {
        Track trackB = makeExtTrack(collideId, item);
        trackB.queueOccurrenceId = TypeId::mint("occurrence").format();
        auto resB = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        fx.host->resolver().resolve(trackB, ResolvePurpose::Play, QualityPolicy{},
            [resB](Async::Result<PlayableSource> r) { *resB = std::move(r); });
        NT_VERIFY(nt::waitFor([resB] { return resB->has_value(); }, 5000));
        NT_VERIFY(!(*resB)->ok());
        NT_COMPARE((*resB)->error.code, expectedCode);
    };
    expectRejectedCollision("collide-missing-connection", "stale_connection");
    expectRejectedCollision("collide-missing-occurrence", "invalid_media_handle");
    expectRejectedCollision("collide-mismatched-occurrence", "invalid_media_handle");

    // Wrong connection generation on releaseLease must NOT erase A's live lease.
    MediaLease wrongGenLease = sourceA.lease;
    wrongGenLease.connectionGeneration += 1;
    fx.host->resolver().releaseLease(wrongGenLease);
    NT_WAIT(100);

    const std::string collideReleasesPath = (fs::path(fx.stateDir(collideId)) / ("lease_releases.jsonl")).string();
    NT_VERIFY(readJsonl(collideReleasesPath).empty());
    NT_VERIFY(fx.host->resolver().sourceIsCurrent(sourceA));

    // Verify helper still treats occurrence A's lease-1 as live via lease.check.
    auto checkRes = std::make_shared<std::optional<Async::Result<LeaseCheckResult>>>();
    fx.host->resolver().checkLease(sourceA.lease,
        [checkRes](Async::Result<LeaseCheckResult> r) { *checkRes = std::move(r); });
    NT_VERIFY(nt::waitFor([checkRes] { return checkRes->has_value(); }, 5000));
    NT_VERIFY((*checkRes)->ok());

    // Finally release occurrence A's genuine lease and verify clean release.
    fx.host->resolver().releaseLease(sourceA.lease);
    NT_VERIFY(nt::waitFor([&] { return readJsonl(collideReleasesPath).size() >= 1; }, 5000));
    NT_COMPARE(nj::getString(readJsonl(collideReleasesPath).front(), "lease"), "lease-1");
    NT_COMPARE(nj::getString(readJsonl(collideReleasesPath).front(), "occurrence"), trackA.queueOccurrenceId);
}

void ExtensionLeasesReportingTest::leaseLifecycleReleaseInvalidateRevalidateAndLiveness()
{
    const std::string id = "example.leases";
    const std::string expiringId = "example.expiring";

    HostFixture fx;
    fx.timing.maintenanceMs = 50;
    fx.timing.idleMs = 200;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.addE1b(expiringId, "expire-check"));
    NT_VERIFY(fx.start());
    const std::vector<std::string> grants{"connections", "lease"};
    NT_VERIFY(fx.enableAndConnect(id, grants));
    NT_VERIFY(fx.enableAndConnect(expiringId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    std::int64_t fakeClock = currentEpochMs();
    player.setClock([&] { return fakeClock; });
    player.setLongPauseThresholdMs(5000);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // 1. Play track 1 with track 2 queued: active + prepared leases held; active lease prevents idle stop.
    player.resetQueue({
        makeExtTrack(id, "item-1", "One"),
        makeExtTrack(id, "item-2", "Two"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl((fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string()).size() >= 2;
    }, 5000));
    const std::string firstLease = player.activeSource().lease.leaseId;
    const std::string firstOcc = player.currentOccurrenceId();

    // Wait longer than idleMs (200ms) -> active lease MUST keep helper Ready (liveness).
    NT_WAIT(350);
    NT_COMPARE(fx.stateOf(id), std::optional{ExtensionStatus::State::Ready});

    // 2. Unrelated queue edit (append row 3, remove row 3) preserves current play & active lease.
    player.appendTracks({makeExtTrack(id, "item-3", "Three")});
    player.removeRows({2});
    NT_COMPARE(player.currentOccurrenceId(), firstOcc);
    NT_VERIFY(player.activeSource().lease.valid());
    NT_COMPARE(player.activeSource().lease.leaseId, firstLease);
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);

    // 3. Long pause revalidation: pause, advance fake clock past threshold, resume -> lease.check runs!
    backend->advancePosition(15000);
    player.togglePlayPause();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    fakeClock += 10000;
    const std::size_t checksBefore = readJsonl((fs::path(fx.stateDir(id)) / ("lease_checks.jsonl")).string()).size();
    player.play();
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl((fs::path(fx.stateDir(id)) / ("lease_checks.jsonl")).string()).size() > checksBefore;
    }, 5000));

    // 4. Skip releases previous lease; stop releases active + prepared leases.
    player.next();
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &rel : readJsonl((fs::path(fx.stateDir(id)) / ("lease_releases.jsonl")).string()))
            if (nj::getString(rel, "lease") == firstLease) return true;
        return false;
    }, 5000));

    // 5. Extension-originated lease.invalidated triggers revalidation on active lease.
    NT_VERIFY(nt::waitFor([&] { return player.activeSource().lease.valid(); }, 5000));
    const std::string secondLease = player.activeSource().lease.leaseId;
    const auto invRes = fx.callAction(id, "invalidate-lease", {{"lease", secondLease}, {"reason", "revoked"}});
    (void)(invRes);
    NT_VERIFY(nt::waitFor([&] {
        return player.activeSource().lease.valid() && player.activeSource().lease.leaseId != secondLease;
    }, 5000));

    // 5b. Quality policy change invalidates active & prepared leases and resolves under new policy.
    {
        const std::string beforeQualityLease = player.activeSource().lease.leaseId;
        QualityPolicy changedPolicy;
        changedPolicy.mode = QualityPolicy::Mode::BestAvailable;
        changedPolicy.requested = {.codec = "flac", .bitDepth = 16, .sampleRateHz = 44100, .channels = 2};
        player.setQualityPolicy(changedPolicy);
        NT_VERIFY(nt::waitFor([&] {
            return player.activeSource().lease.valid() && player.activeSource().lease.leaseId != beforeQualityLease;
        }, 5000));
        NT_VERIFY(nt::waitFor([&] {
            for (const auto &rel : readJsonl((fs::path(fx.stateDir(id)) / ("lease_releases.jsonl")).string()))
                if (nj::getString(rel, "lease") == beforeQualityLease) return true;
            return false;
        }, 5000));
    }

    // 5c. Stale resolve cannot start or prepare the wrong occurrence and releases its orphaned lease.
    {
        class StaleGuardResolver final : public MediaResolver {
        public:
            Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
            {
                return resolve(track, purpose, QualityPolicy{}, std::move(done));
            }
            Async::RequestId resolve(const Track &track, ResolvePurpose purpose, const QualityPolicy &, Done done, std::uint64_t = 0) override
            {
                const Async::RequestId id = ++nextId;
                if (purpose == ResolvePurpose::Play && track.path.ends_with("/slow-a")) {
                    staleDone = std::move(done);
                    staleOcc = track.queueOccurrenceId;
                    return id;
                }
                PlayableSource src;
                src.url = "file:///tmp/fast-b.wav";
                src.expiresAtMs = currentEpochMs() + 3600000;
                src.lease = {"example.guard", "lease-fast-" + std::to_string(id), track.queueOccurrenceId, "c1", 1, 1, src.expiresAtMs};
                done({id, 0, Async::Status::Ok, std::move(src), {}});
                return id;
            }
            void cancel(Async::RequestId) override {}
            void releaseLease(const MediaLease &lease) override { released.push_back(lease.leaseId); }
            Async::RequestId nextId = 0;
            Done staleDone;
            std::string staleOcc;
            std::vector<std::string> released;
        };
        auto *guardBackend = new FakeBackend();
        PlayerCore guardPlayer(guardBackend);
        StaleGuardResolver guardResolver;
        guardPlayer.setMediaResolver(&guardResolver);
        guardPlayer.resetQueue({
            makeExtTrack("example.guard", "slow-a", "Slow A"),
            makeExtTrack("example.guard", "fast-b", "Fast B"),
        });
        guardPlayer.playAt(0);
        NT_VERIFY(static_cast<bool>(guardResolver.staleDone));
        guardPlayer.playAt(1);
        NT_COMPARE(guardPlayer.queueIndex(), 1);
        NT_COMPARE(guardBackend->m_current, "file:///tmp/fast-b.wav");
        // Now deliver the stale resolve for occurrence A: MUST NOT hijack occurrence B and MUST release its lease!
        PlayableSource staleSrc;
        staleSrc.url = "file:///tmp/stale-a.wav";
        staleSrc.expiresAtMs = currentEpochMs() + 3600000;
        staleSrc.lease = {"example.guard", "lease-stale-a", guardResolver.staleOcc, "c1", 1, 1, staleSrc.expiresAtMs};
        guardResolver.staleDone({1, 0, Async::Status::Ok, std::move(staleSrc), {}});
        NT_COMPARE(guardPlayer.queueIndex(), 1);
        NT_COMPARE(guardBackend->m_current, "file:///tmp/fast-b.wav");
        NT_VERIFY(vecContains(guardResolver.released, "lease-stale-a"));
        guardPlayer.setMediaResolver(nullptr);
    }

    const auto retired = fx.activeConnection(id)->ref;
    fx.callAction(id, "switch-account", {{"account", "acct-replacement"}});
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    NT_TRY_VERIFY(!fx.outboxEvents(id, true).empty());
    for (const auto &event : fx.outboxEvents(id, true))
        NT_COMPARE(nj::getString(event, "connection"), retired.id);

    // 7. Prepared lease expiry at gapless boundary: lease.check fails -> re-resolves with purpose="revalidate"!
    player.resetQueue({
        makeExtTrack(expiringId, "item-a", "A"),
        makeExtTrack(expiringId, "item-b", "B"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && player.preparedSource().lease.valid()
            && readJsonl((fs::path(fx.stateDir(expiringId)) / ("resolves.jsonl")).string()).size() >= 2;
    }, 5000));
    NT_VERIFY(backend->m_prepared.empty());
    backend->triggerAboutToNeedNext();
    NT_VERIFY(nt::waitFor([&] {
        return !readJsonl((fs::path(fx.stateDir(expiringId)) / ("lease_checks.jsonl")).string()).empty();
    }, 2000));
    backend->triggerNaturalEnd();
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &r : readJsonl((fs::path(fx.stateDir(expiringId)) / ("resolves.jsonl")).string()))
            if (nj::getString(r, "purpose") == "revalidate" && nj::getString(r, "item") == "item-b")
                return true;
        return false;
    }, 5000));

    // A helper with released leases and acknowledged reports can idle out.
    player.stop();
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fx.status(expiringId);
        return st && st->outboxBacklog == 0 && st->state == ExtensionStatus::State::Stopped;
    }, 5000));
}

void ExtensionLeasesReportingTest::acknowledgementsAndPlaybackFollowTheRecordedAccount()
{
    const std::string id = "example.accounts";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "ack-second-account"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const auto first = fx.activeConnection(id)->ref;
    const auto eventsPath = (fs::path(fx.stateDir(id)) / ("events.jsonl")).string();
    const auto resolvePath = (fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string();
    const auto record = [&](const ExtensionConnectionRef &account, const std::string &item) {
        PlaybackSessionEvent event;
        event.sessionId = nt::randomUuid();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Stopped;
        event.trackPath = makeExtTrack(id, item).path;
        event.connectionId = account.id;
        event.connectionGeneration = account.generation;
        event.atMs = currentEpochMs();
        fx.host->recordSessionEvent(event);
    };
    record(first, "for-first");
    NT_TRY_COMPARE(readJsonl(eventsPath).size(), 1);
    NT_COMPARE(fx.outboxEvents(id, true).size(), 1);
    fx.callAction(id, "switch-account", {{"account", "second"}});
    NT_TRY_VERIFY(fx.activeConnection(id) && fx.activeConnection(id)->ref.id != first.id);
    const auto second = fx.activeConnection(id)->ref;
    record(first, "still-for-first");
    record(second, "for-second");
    NT_TRY_COMPARE(readJsonl(eventsPath).size(), 2);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(readJsonl(eventsPath).back(), "data"), "item"), "for-second");
    NT_TRY_COMPARE(fx.outboxEvents(id, true).size(), 2);
    for (const auto &event : fx.outboxEvents(id, true))
        NT_COMPARE(nj::getString(event, "connection"), first.id);

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    auto track = makeExtTrack(id, "retained-first");
    track.extensionConnectionId = first.id;
    nt::SignalSpy blocked(player.trackStartBlocked);
    nt::SignalSpy skipped(player.trackStartSkipped);
    nt::SignalSpy attempts(player.playbackSessionEvent);
    player.resetQueue({track}, 0, 1);
    player.playAt(0);
    NT_COMPARE(blocked.size(), 1);
    NT_VERIFY(skipped.empty());
    NT_VERIFY(attempts.empty());
    NT_COMPARE(player.queueIndex(), 0);
    NT_COMPARE(player.playNextInsertIndex(), 1);
    NT_VERIFY(backend->playUrls.empty());
    NT_VERIFY(readJsonl(resolvePath).empty());
    NT_COMPARE(fx.outboxEvents(id).size(), 3);

    track.extensionConnectionId = second.id;
    player.resetQueue({track});
    player.playAt(0);
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(nj::getString(readJsonl(resolvePath).back(), "connection"), second.id);
    NT_COMPARE(player.activeSource().connectionId, second.id);

    const std::string lazyId = "example.lazy-account";
    HostFixture lazy;
    lazy.timing.maintenanceMs = 50;
    lazy.timing.idleMs = 300;
    NT_VERIFY(lazy.addE1b(lazyId, {}, {"actions", "media.resolve"}));
    NT_VERIFY(lazy.start());
    NT_VERIFY(lazy.enableAndConnect(lazyId, {"connections", "lease"}));
    const auto stored = lazy.activeConnection(lazyId)->ref;
    NT_TRY_COMPARE(lazy.stateOf(lazyId), std::optional{ExtensionStatus::State::Stopped});
    auto *lazyBackend = new FakeBackend;
    PlayerCore lazyPlayer(lazyBackend);
    lazyPlayer.setMediaResolver(&lazy.host->resolver());
    nt::SignalSpy lazySkipped(lazyPlayer.trackStartSkipped);
    nt::SignalSpy lazyBlocked(lazyPlayer.trackStartBlocked);
    auto retained = makeExtTrack(lazyId, "lazy-occurrence");
    retained.extensionConnectionId = stored.id;
    lazyPlayer.resetQueue({retained});
    lazyPlayer.playAt(0);
    NT_TRY_COMPARE(lazyBackend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(lazyPlayer.activeSource().connectionId, stored.id);
    NT_VERIFY(lazyPlayer.activeSource().connectionGeneration > stored.generation);

    NT_VERIFY(nj::getBool(
        lazy.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", lazyId}}), "ok"));
    lazy.callAction(lazyId, "switch-account", {{"account", "replacement"}});
    NT_TRY_VERIFY(lazy.activeConnection(lazyId) && lazy.activeConnection(lazyId)->ref.id != stored.id);
    const auto replacement = lazy.activeConnection(lazyId)->ref;
    NT_TRY_COMPARE(lazy.stateOf(lazyId), std::optional{ExtensionStatus::State::Stopped});
    retained.extensionConnectionId = replacement.id;
    lazyPlayer.resetQueue({retained});
    lazyPlayer.playAt(0);
    NT_TRY_COMPARE(lazyBlocked.size(), 1);
    NT_VERIFY(lazySkipped.empty());
    NT_COMPARE(lazyBackend->playUrls.size(), 1);
    NT_COMPARE(readJsonl((fs::path(lazy.stateDir(lazyId)) / ("resolves.jsonl")).string()).size(), 1);

}

void ExtensionLeasesReportingTest::qualityChangeCancelsWireResolveAndFencesPausedSource()
{
    const std::string id = "example.policy";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "hold-first-resolve"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const fs::path fixture(fx.stateDir(id));
    const auto resolves = (fixture / "resolves.jsonl").string();
    const auto releases = (fixture / "lease_releases.jsonl").string();
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.resetQueue({makeExtTrack(id, "track-hires")});

    player.playAt(0);
    NT_TRY_COMPARE(readJsonl(resolves).size(), 1);
    QualityPolicy cd{QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 16}};
    player.setQualityPolicy(cd);
    NT_VERIFY(touchFile((fixture / "complete-resolve").string()));
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(backend->playUrls.size(), 1);
    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 16);
    NT_TRY_VERIFY(std::ranges::any_of(readJsonl(releases), [](const auto &row) {
        return nj::getString(row, "lease") == "lease-1";
    }));

    player.togglePlayPause();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    const std::string session = player.currentPlaybackSessionId();
    player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 24}});
    player.play();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(backend->playUrls.size(), 2);
    NT_COMPARE(player.activeSource().actualRendition.bitDepth, 24);
    NT_COMPARE(player.currentPlaybackSessionId(), session);
}

void ExtensionLeasesReportingTest::nativeDelayedServiceSource_data()
{
    nt::addRow("revoke-held", false, false, false, false, true);
    nt::addRow("supersede-held", false, true, false, false, true);
    nt::addRow("supersede-preroll", true, true, false, false, true);
    nt::addRow("revoke-after-endpoint-loss", true, false, true, false, true);
    nt::addRow("expired-direct-return", false, false, false, true, true);
    nt::addRow("expired-shared-return-without-lease", true, false, true, true, false);
}

void ExtensionLeasesReportingTest::nativeDelayedServiceSource()
{
    const auto [outputAvailableVal, changeQuality, sharedEndpointLoss, expiresWhileHeld, grantLease] =
        nt::fetch<bool, bool, bool, bool, bool>();
    bool outputAvailable = outputAvailableVal;
    const std::string id = "example.delayed";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    std::vector<std::string> grants{"connections"};
    if (grantLease) grants.push_back("lease");
    NT_VERIFY(fx.enableAndConnect(id, grants));
    nt::TestTcpServer origin;
    NT_VERIFY(origin.listen());
    const auto wav = readRawFile((fs::path(fx.paths.dataRoot) / (id + "/fixture.wav")).string());
    NT_VERIFY(!wav.empty());
    NT_VERIFY(touchFile((fs::path(fx.stateDir(id)) / ("fixture-http")).string(), std::to_string(origin.serverPort())));
    std::vector<std::string> opened;
    std::vector<std::unique_ptr<nt::TestSocket>> sockets;
    nt::TestSocket *audioRequest = nullptr;
    origin.onNewConnection([&] {
        auto owned = origin.nextPendingConnection();
        if (!owned) return;
        nt::TestSocket *socket = owned.get();
        sockets.push_back(std::move(owned));
        socket->onDisconnected([&audioRequest, socket] {
            if (audioRequest == socket) audioRequest = nullptr;
        });
        socket->onReadyRead([&, socket] {
            if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
            const std::string req = socket->readAll();
            const std::size_t sp1 = req.find(' ');
            const std::size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req.find(' ', sp1 + 1);
            const std::string path = (sp1 != std::string::npos && sp2 != std::string::npos)
                ? req.substr(sp1 + 1, sp2 - sp1 - 1) : std::string();
            opened.push_back(path);
            if (path.find("/native-delayed/2/") != std::string::npos) audioRequest = socket;
        });
    });

    const bool startsInPreroll = outputAvailable;
    auto *backend = new GStreamerPlaybackBackend;
    PlaybackProfile profile;
    profile.mode = "bit-perfect";
    backend->setProfile(profile);
    backend->setDirectDeviceCheck([&](const auto &, const auto &) {
        return PlaybackBackend::DirectDevice{outputAvailable, "hw:0", "Fixture"};
    });
    std::int64_t clock = currentEpochMs();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.setClock([&] { return clock; });
    const int initialDepth = grantLease ? 16 : 24;
    player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = initialDepth}});
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy finished(backend->finished);
    player.resetQueue({makeExtTrack(id, "native-delayed")});
    player.playAt(0);
    NT_TRY_VERIFY(backend->hasSource());
    if (startsInPreroll) {
        NT_TRY_COMPARE(opened.size(), 1);
        NT_VERIFY(opened.front().find("/native-delayed/1/" + std::to_string(initialDepth)) != std::string::npos);
    } else {
        NT_COMPARE(backend->state(), PlaybackBackend::State::Buffering);
        NT_VERIFY(opened.empty());
    }
    const std::string endpoint = "fixture-shared-endpoint";
    if (sharedEndpointLoss) {
        // Send the endpoint transition through the production callbacks while
        // the real playbin uses the silent test sink.
        backend->m_sinkFactory = "pipewiresink";
        backend->m_profile.mode = "shared";
        backend->m_profile.sharedEndpoint = endpoint;
        backend->m_profile.sharedEndpointFallback = false;
        backend->handleEndpointRemoved(endpoint);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Buffering);
    }
    const std::string session = player.currentPlaybackSessionId();
    NT_VERIFY(!session.empty());
    const auto storedStart = nj::parseJsonObject(outboxQuery(fx.paths.outboxPath,
        "SELECT payload FROM events WHERE extension_id=? AND session=? AND event_seq=1", {id, session}).toBytes()).value_or(nj::Json::object());
    NT_COMPARE(nj::getString(storedStart, "kind"), "started");
    if (expiresWhileHeld) {
        NT_COMPARE(player.activeSource().lease.valid(), grantLease);
        clock = player.activeSource().expiresAtMs + 1;
        // The producer of the next handle uses wall time. Only the old
        // handle's expiry needs the advanced clock at the reopen boundary.
        backend->serviceSourceOpenBlocked.connect([&](std::int64_t, bool) {
            clock = currentEpochMs();
        });
    } else if (changeQuality) {
        player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 24}});
    } else {
        fx.callAction(id, "invalidate-lease", {{"lease", "lease-1"}});
        NT_TRY_VERIFY(!player.activeSource().lease.valid());
    }
    outputAvailable = true;
    if (sharedEndpointLoss) backend->handleEndpointAdded(endpoint);
    else backend->retryDirectDevice();
    if (!expiresWhileHeld) {
        NT_WAIT(100);
        NT_COMPARE(opened.size(), startsInPreroll ? 1 : 0);
        NT_VERIFY(!audioRequest);
        NT_VERIFY(!backend->hasSource());
        NT_COMPARE(finished.size(), 0);
        player.play();
    }
    NT_TRY_VERIFY(audioRequest);
    NT_COMPARE(opened.size(), startsInPreroll ? 2 : 1);
    const auto rendition = std::to_string(changeQuality ? 24 : initialDepth);
    NT_VERIFY(opened.back().find("/native-delayed/2/" + rendition) != std::string::npos);
    NT_COMPARE(player.activeSource().lease.leaseId, grantLease ? std::string("lease-2") : std::string());
    NT_COMPARE(player.currentPlaybackSessionId(), session);
    audioRequest->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: audio/wav\r\nContent-Length: "
                       + std::to_string(wav.size()) + "\r\n\r\n" + wav);
    audioRequest->disconnectFromHost();
    NT_TRY_COMPARE(finished.size(), 1);
    NT_TRY_COMPARE(outboxQuery(fx.paths.outboxPath,
        "SELECT ended FROM sessions WHERE extension_id=? AND session=?", {id, session}).toInt(), 1);
    NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT count(*) FROM sessions WHERE extension_id=?", {id}).toInt(), 1);
    const auto terminal = nj::parseJsonObject(outboxQuery(fx.paths.outboxPath,
        "SELECT payload FROM sessions WHERE extension_id=? AND session=?", {id, session}).toBytes()).value_or(nj::Json::object());
    NT_COMPARE(nj::getString(terminal, "kind"), "ended");
    NT_COMPARE(nj::getString(terminal, "reason"), "natural");
}

void ExtensionLeasesReportingTest::lateResolveReservesReleaseAtProcessLimit()
{
    const std::string id = "example.late-resolve";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "duplicate-late-success"));
    auto manifest = ExtensionManifestReader::read(
        (fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string());
    NT_VERIFY(manifest.valid);
    manifest.status.granted = manifest.status.capabilities;
    manifest.status.granted.push_back("lease");
    manifest.status.granted.push_back("connections");
    ExtensionProcess process(manifest, fx.filePath("data"),
                             fx.filePath("state"),
                             fx.filePath("cache"));
    const ExtensionConnectionRef scope{std::string(32, '1'), 7};
    process.requested = [&](const auto &method, const auto &, const auto &, auto reply) {
        if (method == "connections.open") reply(scope.toJson(), {});
        else reply({}, "unknown_method");
    };
    NT_VERIFY(process.start());
    NT_TRY_VERIFY(process.ready());
    NT_TRY_COMPARE(readJsonl(fx.filePath("state/connections.jsonl")).size(), 1);
    auto params = scope.toJson();
    params["item"] = "held";
    params["occurrence"] = "synthetic-occurrence";
    int terminal = 0;
    std::string timedOut, reentrant;
    process.request(1, "media.resolve", params, 100, [&](auto result) {
        ++terminal;
        timedOut = result.error.code;
        process.request(17, "media.resolve", params, 2000, [&](auto again) { reentrant = again.error.code; });
    });
    for (int i = 2; i <= 16; ++i)
        process.request(i, "fixture.fill", {}, 2000, [](auto) {});
    // Drive the actual process wire read past the deadline before the Qt timeout
    // event runs, so the late success itself retires the caller.
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    NT_VERIFY(touchFile(fx.filePath("state/complete-resolve")));
    NT_VERIFY(process.waitForReadyRead(1000));
    NT_COMPARE(terminal, 1);
    NT_COMPARE(timedOut, "timeout");
    const auto releases = fx.filePath("state/lease_releases.jsonl");
    NT_TRY_COMPARE(readJsonl(releases).size(), 1);
    NT_COMPARE(reentrant, "extension_busy");
    const auto release = readJsonl(releases).front();
    NT_COMPARE(nj::getString(release, "lease"), "lease-1");
    NT_COMPARE(nj::getString(release, "occurrence"), "synthetic-occurrence");
    NT_COMPARE(ExtensionConnectionRef::read((release)), std::optional{scope});
    NT_TRY_VERIFY(process.idle());
    std::string laterLease;
    process.request(18, "media.resolve", params, 2000, [&](auto result) {
        if (result.ok()) laterLease = nj::getString(*result.value, "lease");
    });
    NT_TRY_COMPARE(laterLease, "lease-2");
    NT_COMPARE(terminal, 1);
    NT_COMPARE(readJsonl(releases).size(), 1);
}

void ExtensionLeasesReportingTest::nativeAdvanceRequiresDurableStart()
{
    const std::string id = "example.native-advance";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "expire-check"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy skipped(player.trackStartSkipped);
    nt::SignalSpy preparedStarted(backend->preparedTrackStarted);
    const auto resolves = (fs::path(fx.stateDir(id)) / ("resolves.jsonl")).string();
    const auto run = [&] {
        player.resetQueue({makeExtTrack(id, "native-first"), makeExtTrack(id, "native-second")});
        player.playAt(0);
    };
    run();
    NT_TRY_VERIFY(player.currentTrack().path.ends_with("/native-second"));
    NT_COMPARE(preparedStarted.size(), 0);
    NT_VERIFY(std::ranges::any_of(readJsonl(resolves), [](const auto &row) {
        return nj::getString(row, "item") == "native-second"
            && nj::getString(row, "purpose") == "revalidate";
    }));
    player.stop();

    // A write-only fault installed after the worker initialized permits the
    // first stream and the successor resolve. The successor cannot open.
    NT_VERIFY(outboxQuery(fx.paths.outboxPath, R"(CREATE TRIGGER reject_second_start BEFORE INSERT ON events
        WHEN json_extract(NEW.payload,'$.kind')='started'
         AND json_extract(NEW.payload,'$.item')='native-second'
        BEGIN SELECT RAISE(ABORT,'fixture write fault'); END)").isValid());
    run();
    NT_TRY_COMPARE(skipped.size(), 1);
    NT_COMPARE(preparedStarted.size(), 0);
    NT_VERIFY(player.currentTrack().path.ends_with("/native-first"));
    NT_VERIFY(!backend->hasSource());
    NT_VERIFY(!fx.host->isStorageHealthy());
}

void ExtensionLeasesReportingTest::nativeLoopbackDeliveryRefusesRedirects()
{
    const std::string id = "example.loopback";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id, "timing"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const auto wav = readRawFile((fs::path(fx.paths.dataRoot) / (id + "/fixture.wav")).string());
    NT_VERIFY(!wav.empty());

    nt::TestTcpServer origin, redirected;
    NT_VERIFY(origin.listen());
    NT_VERIFY(redirected.listen());
    int requests = 0;
    int redirects = 0;
    std::vector<std::unique_ptr<nt::TestSocket>> originSockets;
    origin.onNewConnection([&] {
        auto owned = origin.nextPendingConnection();
        if (!owned) return;
        nt::TestSocket *socket = owned.get();
        originSockets.push_back(std::move(owned));
        socket->onReadyRead([&, socket] {
            if (socket->bytesAvailable() < 4 || socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
            const auto request = socket->readAll();
            ++requests;
            if (request.find("/native-redirect") != std::string::npos) {
                ++redirects;
                socket->write("HTTP/1.1 302 Found\r\nConnection: close\r\nContent-Length: 0\r\nLocation: http://127.0.0.1:"
                              + std::to_string(redirected.serverPort()) + "/track.wav\r\n\r\n");
            } else {
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\n\r\n" + wav);
            }
            socket->disconnectFromHost();
        });
    });
    NT_VERIFY(touchFile((fs::path(fx.stateDir(id)) / ("fixture-http")).string(), std::to_string(origin.serverPort())));
    const nt::ScopedEnv proxyEnv("http_proxy", "http://127.0.0.1:" + std::to_string(redirected.serverPort()));
    int prohibited = 0;
    redirected.onNewConnection([&] { ++prohibited; });
    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy errors(backend->errorOccurred);
    nt::SignalSpy finished(backend->finished);
    player.resetQueue({makeExtTrack(id, "native-http")});
    player.playAt(0);
    NT_TRY_COMPARE(finished.size(), 1);
    NT_COMPARE(errors.size(), 0);
    NT_VERIFY(requests >= 1);
    player.resetQueue({makeExtTrack(id, "native-redirect")});
    player.playAt(0);
    NT_TRY_VERIFY(!errors.empty());
    NT_VERIFY(redirects >= 1);
    NT_COMPARE(prohibited, 0);
}

void ExtensionLeasesReportingTest::activeLoopbackLeaseSurvivesIdleTimeout()
{
    const std::string id = "example.loopback-idle";
    HostFixture fx;
    fx.timing.maintenanceMs = 25;
    fx.timing.idleMs = 180;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    auto *backend = new FakeBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    player.resetQueue({makeExtTrack(id, "track-gateway")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    NT_COMPARE(player.activeSource().deliveryKind, "loopback-gateway");
    NT_VERIFY(player.activeSource().lease.valid());

    // Pause and wait beyond idleMs: active lease must keep the loopback gateway process alive.
    player.togglePlayPause();
    NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
    NT_WAIT(420);
    NT_COMPARE(fx.stateOf(id), std::optional{ExtensionStatus::State::Ready});

    // Stopping releases the lease and allows the idle timer to reclaim the extension cleanly.
    player.stop();
    NT_VERIFY(nt::waitFor([&] { return fx.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
}

void ExtensionLeasesReportingTest::loopbackGatewayRangeSeeking()
{
    const std::string id = "example.loopback-range";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const auto wav = readRawFile((fs::path(fx.paths.dataRoot) / (id + "/fixture.wav")).string());
    NT_VERIFY(wav.size() > 64);

    nt::TestTcpServer origin, decoy;
    NT_VERIFY(origin.listen());
    NT_VERIFY(decoy.listen());
    int requests = 0;
    int rangeRequests = 0;
    std::vector<std::unique_ptr<nt::TestSocket>> originSockets;
    origin.onNewConnection([&] {
        auto owned = origin.nextPendingConnection();
        if (!owned) return;
        nt::TestSocket *socket = owned.get();
        originSockets.push_back(std::move(owned));
        socket->onReadyRead([&, socket] {
            if (socket->bytesAvailable() < 4 || socket->peek(8192).find("\r\n\r\n") == std::string::npos) return;
            const auto request = socket->readAll();
            ++requests;
            const std::size_t total = wav.size();
            std::size_t start = 0;
            std::size_t end = total - 1;
            bool partial = false;
            std::size_t pos = 0;
            while (pos < request.size()) {
                const std::size_t nl = request.find('\n', pos);
                const std::string line = trimAscii(nl == std::string::npos
                    ? std::string_view(request).substr(pos)
                    : std::string_view(request).substr(pos, nl - pos));
                pos = (nl == std::string::npos) ? request.size() : nl + 1;
                const std::string low = toLowerAscii(line);
                if (low.starts_with("range: bytes=")) {
                    const std::string spec = line.substr(13);
                    const std::size_t dash = spec.find('-');
                    if (dash != std::string::npos) {
                        const std::string startStr = spec.substr(0, dash);
                        char *endp = nullptr;
                        const long long parsedStart = std::strtoll(startStr.c_str(), &endp, 10);
                        if (endp != startStr.c_str() && *endp == '\0' && parsedStart >= 0
                            && static_cast<std::size_t>(parsedStart) < total) {
                            start = static_cast<std::size_t>(parsedStart);
                            const std::string endStr = spec.substr(dash + 1);
                            if (!endStr.empty()) {
                                char *endp2 = nullptr;
                                const long long parsedEnd = std::strtoll(endStr.c_str(), &endp2, 10);
                                if (endp2 != endStr.c_str() && *endp2 == '\0'
                                    && parsedEnd >= parsedStart
                                    && static_cast<std::size_t>(parsedEnd) < total) {
                                    end = static_cast<std::size_t>(parsedEnd);
                                }
                            }
                            partial = true;
                            ++rangeRequests;
                        }
                    }
                }
            }
            const std::string slice = wav.substr(start, end - start + 1);
            if (partial) {
                socket->write("HTTP/1.1 206 Partial Content\r\nConnection: close\r\nAccept-Ranges: bytes\r\n"
                              "Content-Type: audio/wav\r\nContent-Range: bytes "
                              + std::to_string(start) + "-" + std::to_string(end) + "/"
                              + std::to_string(total) + "\r\nContent-Length: "
                              + std::to_string(slice.size()) + "\r\n\r\n" + slice);
            } else {
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nAccept-Ranges: bytes\r\n"
                              "Content-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(slice.size()) + "\r\n\r\n" + slice);
            }
            socket->disconnectFromHost();
        });
    });

    NT_VERIFY(touchFile((fs::path(fx.stateDir(id)) / ("fixture-http")).string(), std::to_string(origin.serverPort())));
    const nt::ScopedEnv proxyEnv("http_proxy", "http://127.0.0.1:" + std::to_string(decoy.serverPort()));
    int prohibited = 0;
    decoy.onNewConnection([&] { ++prohibited; });

    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    nt::SignalSpy errors(backend->errorOccurred);
    nt::SignalSpy finished(backend->finished);
    bool sawPlaying = false;
    auto playingConn = backend->stateChanged.connectScoped([&](PlaybackBackend::State st) {
        if (st == PlaybackBackend::State::Playing) sawPlaying = true;
    });

    player.resetQueue({makeExtTrack(id, "native-http")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return sawPlaying && backend->state() == PlaybackBackend::State::Playing; }, 5000));
    player.seekTo(50);
    NT_TRY_COMPARE(finished.size(), std::size_t{1});
    NT_COMPARE(errors.size(), std::size_t{0});
    NT_VERIFY(requests >= 1);
    NT_COMPARE(prohibited, 0);
}

void ExtensionLeasesReportingTest::nativeShutdownCorrelatesAcceptedHistory()
{
    const std::string id = "example.shutdown-history";
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }
    NT_VERIFY(fx.addE1b(id));
    auto *backend = new FakeBackend;
    AppCore app(std::move(stores), backend, nullptr);
    auto *host = app.extensionHost();
    NT_TRY_VERIFY(host->isStorageHealthy());
    NT_VERIFY(host->setEnabled(id, true, false, {"lease"}));
    app.player()->resetQueue({makeExtTrack(id, "correlated")});
    app.player()->playAt(0);
    NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    const auto session = app.player()->currentPlaybackSessionId();
    NT_VERIFY(!session.empty());

    auto release = std::make_shared<std::counting_semaphore<>>(0);
    app.historyWriter()->write([release](auto &) -> std::int64_t { return release->try_acquire_for(std::chrono::milliseconds(2500)) ? 0 : -1; });
    app.listenTracker()->listenReached(app.player()->currentTrack(), currentEpochSecs());
    std::optional<bool> clean;
    app.beginShutdown([&](bool ok) { clean = ok; }, std::chrono::milliseconds(3000));
    NT_VERIFY(!clean.has_value());
    (void)nj::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(75), [release] { release->release(); });
    NT_TRY_VERIFY(clean.has_value());
    NT_VERIFY(*clean);
    NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT session FROM session_listens").toString(), session);
    NT_VERIFY(outboxQuery(fx.paths.outboxPath, "SELECT listen_id FROM session_listens").toString().starts_with("legacy:"));
}

void ExtensionLeasesReportingTest::selectedHistoryRecoversCommittedSessionCorrelation()
{
    const std::string id = "example.selected-history";
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }
    NT_VERIFY(fx.addE1b(id));
    const auto generation = GenerationId::mint();
    const auto path = HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(path);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        NT_TRY_VERIFY(ready.has_value());
        NT_VERIFY(*ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        NT_TRY_VERIFY(closed);
    }

    const auto historyFile = selectedDatabase(stores.profile(), generation, "history.sqlite");
    const auto acceptedHistory = historyFile + ".accepted";
    std::string priorWitness;
    NT_VERIFY(!readRawFile(acceptedHistory).empty());
    const std::string stageCount = "SELECT count(*) FROM scrobble_meta WHERE key LIKE 'session-listen/%'";
    const std::string pendingCount = "SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'";
    const std::string mappingCount = "SELECT count(*) FROM session_listens";
    std::string playbackSession, connection, occurrence, listen, deliveryFile;
    ScrobbleDeliveryPath deliveryPath;
    WitnessFault witness(historyFile);
    const auto backend = [] { return new FakeBackend; };
    {
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        nt::SignalSpy environment(runtime.environmentReady);
        nt::SignalSpy stopped(runtime.stopped);
        runtime.start(stores, generation);
        NT_TRY_VERIFY(runtime.isReady());
        deliveryPath = environment.arg<0>(0).scrobbleDelivery;
        deliveryFile = deliveryPath.file.path();
        auto *app = runtime.inlineRuntime();
        NT_VERIFY(app);
        auto *host = app->extensionHost();
        NT_TRY_VERIFY(host->isStorageHealthy());
        NT_VERIFY(host->setEnabled(id, true, false, {"connections", "lease"}));
        NT_VERIFY(nj::getBool(
            host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id}}), "ok"));
        NT_TRY_VERIFY(std::ranges::any_of(host->extensions(), [&](const auto &extension) {
            return extension.id == id && std::ranges::any_of(extension.connections, [](const auto &account) {
                return account.connected;
            });
        }));
        app->player()->resetQueue({makeExtTrack(id, "selected")});
        app->player()->playAt(0);
        NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
        playbackSession = app->player()->currentPlaybackSessionId();
        connection = app->player()->activeSource().connectionId;
        occurrence = app->player()->currentTrack().queueOccurrenceId;
        NT_VERIFY(!playbackSession.empty() && !connection.empty());

        NT_VERIFY(witness.block());
        // Startup and playback can commit before the fault. Compare with the
        // exact accepted witness that the fault displaced, before the listen.
        priorWitness = readRawFile(acceptedHistory + ".saved");
        NT_VERIFY(!priorWitness.empty());
        NT_COMPARE(outboxQuery(historyFile, "SELECT count(*) FROM ops_command WHERE kind='native-listen'").toInt(), 0);
        nt::SignalSpy notices(app->notice);
        app->listenTracker()->listenReached(app->player()->currentTrack(), 1700000100);
        NT_TRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
            return std::get<0>(args).starts_with("Listening history write failed");
        }));
        listen = outboxQuery(historyFile, "SELECT listen_id FROM ops_command WHERE kind='native-listen'").toString();
        NT_VERIFY(listen.starts_with("listen_"));
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 0);
        NT_COMPARE(outboxQuery(deliveryFile, stageCount).toInt(), 0);
        NT_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 1);
        {
            const auto snapshot = HistoryStore::open(*path);
            NT_VERIFY(snapshot);
            const auto row = snapshot->find(listen);
            NT_VERIFY(row && *row);
            const auto &body = (*row)->body;
            const std::string_view portable(reinterpret_cast<const char *>(body.data()), body.size());
            NT_VERIFY(portable.find(playbackSession) == std::string_view::npos);
            NT_VERIFY(portable.find(connection) == std::string_view::npos);
        }
        runtime.shutdown();
        NT_TRY_COMPARE(stopped.size(), 1);
        NT_VERIFY(!stopped.arg<0>(0));
    }
    NT_VERIFY(witness.restore());
    NT_COMPARE(readRawFile(acceptedHistory), priorWitness);

    // A staged association without a native receipt has no delivery effect.
    {
        ScrobbleDeliveryStore delivery(deliveryPath);
        NT_VERIFY(delivery.isOpen());
        NT_VERIFY(delivery.stageSessionListen({TypeId::mint("listen").format(),
            id, "rejected-session", {}, {}, connection}));
    }
    NT_VERIFY(outboxQuery(fx.paths.outboxPath, R"(CREATE TRIGGER reject_mapping BEFORE INSERT ON session_listens
        BEGIN SELECT RAISE(ABORT,'fixture correlation write fault'); END)").isValid());
    for (int restart = 0; restart < 3; ++restart) {
        const bool outboxFault = restart == 0;
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        nt::SignalSpy stopped(runtime.stopped);
        nt::SignalSpy notices(runtime.notice);
        runtime.start(stores, generation);
        NT_TRY_VERIFY(runtime.isReady());
        NT_VERIFY(readRawFile(acceptedHistory) != priorWitness);
        if (outboxFault) {
            NT_TRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
                return std::get<0>(args).starts_with("Listening history write failed");
            }));
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 0);
            NT_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 1);
        } else {
            NT_TRY_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 1);
            NT_TRY_COMPARE(outboxQuery(deliveryFile, stageCount).toInt(), 0);
            NT_TRY_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 0);
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT session FROM session_listens").toString(), playbackSession);
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT listen_id FROM session_listens").toString(), listen);
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT connection_id FROM session_listens").toString(), connection);
            NT_COMPARE(outboxQuery(historyFile, "SELECT count(*) FROM ops_command WHERE kind='native-listen'").toInt(), 1);
        }
        runtime.shutdown();
        NT_TRY_COMPARE(stopped.size(), 1);
        if (outboxFault) NT_VERIFY(outboxQuery(fx.paths.outboxPath, "DROP TRIGGER reject_mapping").isValid());
        if (restart == 1) {
            // The outbox may have committed before the pending row could be retired.
            // Replay the committed association exactly. The service track
            // can already have a held recording when the listen is written.
            const auto recording = outboxQuery(fx.paths.outboxPath,
                "SELECT recording_id FROM session_listens");
            NT_VERIFY(recording.isValid());
            NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT occurrence_id FROM session_listens").toString(), occurrence);
            ScrobbleDeliveryStore delivery(deliveryPath);
            NT_VERIFY(delivery.stageSessionListen({listen, id, playbackSession,
                recording.toString(), occurrence, connection}));
        }
    }
}

void ExtensionLeasesReportingTest::selectedHistoryOwnsTheListen_data()
{
    nt::addRow("metadata-fault-without-report-grant", false, false);
    nt::addRow("metadata-fault-after-durable-report-start", true, false);
    nt::addRow("history-refuses-before-commit", true, true);
}

void ExtensionLeasesReportingTest::selectedHistoryOwnsTheListen()
{
    const auto [grantReports, refuseHistory] = nt::fetch<bool, bool>();
    const std::string id = "example.native-listen";
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }
    std::vector<std::string> required{"actions", "media.resolve"};
    if (grantReports) required.push_back("playback.report");
    NT_VERIFY(fx.addE1b(id, {}, required));
    const auto generation = GenerationId::mint();
    const auto path = HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(path);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        NT_TRY_VERIFY(ready && *ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        NT_TRY_VERIFY(closed);
    }

    const auto historyFile = selectedDatabase(stores.profile(), generation, "history.sqlite");
    const std::string count = "SELECT count(*) FROM ops_command WHERE kind='native-listen'";
    const std::string first = "SELECT listen_id FROM ops_command WHERE kind='native-listen'";
    const std::string mappings = "SELECT count(*) FROM session_listens";
    const std::string pending = "SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'";
    const std::string writeFault = "SELECT count(*) FROM sqlite_master WHERE name='refuse_session_stage'";
    const auto backend = [] { return new FakeBackend; };
    std::string delivery, listen, session, connection;
    {
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        nt::SignalSpy environment(runtime.environmentReady);
        nt::SignalSpy stopped(runtime.stopped);
        runtime.start(stores, generation);
        NT_TRY_VERIFY(runtime.isReady());
        delivery = environment.arg<0>(0).scrobbleDelivery.file.path();
        auto *app = runtime.inlineRuntime();
        auto *host = app->extensionHost();
        NT_TRY_VERIFY(host->isStorageHealthy());
        NT_VERIFY(host->setEnabled(id, true, false, {"connections"}));
        NT_VERIFY(nj::getBool(
            host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id}}), "ok"));
        NT_TRY_VERIFY(std::ranges::any_of(host->extensions(), [&](const auto &extension) {
            return extension.id == id && std::ranges::any_of(extension.connections, [](const auto &account) {
                return account.connected;
            });
        }));
        app->player()->resetQueue({makeExtTrack(id, "selected")});
        app->player()->playAt(0);
        NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
        auto *transport = static_cast<FakeBackend *>(app->backend());
        transport->advancePosition(1);
        transport->advancePosition(2);
        session = app->player()->currentPlaybackSessionId();
        connection = app->player()->activeSource().connectionId;
        NT_VERIFY(!session.empty() && !connection.empty());
        NT_VERIFY(!app->player()->activeSource().lease.valid());
        NT_VERIFY(outboxQuery(delivery, R"(CREATE TRIGGER refuse_session_stage BEFORE INSERT ON scrobble_meta
            WHEN NEW.key LIKE 'session-listen/%'
            BEGIN SELECT RAISE(ABORT,'fixture metadata write failure'); END)").isValid());

        sqlite3 *writer = nullptr;
        const auto releaseLock = nt::makeScopeGuard([&] { if (writer) sqlite3_close(writer); });
        if (refuseHistory) {
            NT_COMPARE(sqlite3_open_v2(historyFile.c_str(), &writer, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            NT_COMPARE(sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        }
        nt::SignalSpy notices(app->notice);
        app->listenTracker()->listenReached(app->player()->currentTrack(), 1700000100);
        if (refuseHistory) {
            NT_TRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
                return std::get<0>(args).starts_with("Listening history write failed");
            }));
            NT_COMPARE(sqlite3_exec(writer, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
        } else {
            NT_TRY_COMPARE(outboxQuery(historyFile, count).toInt(), 1);
            listen = outboxQuery(historyFile, first).toString();
            NT_VERIFY(listen.starts_with("listen_"));
        }
        runtime.shutdown();
        NT_TRY_COMPARE(stopped.size(), 1);
        NT_COMPARE(stopped.arg<0>(0), !refuseHistory);
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
    nt::SignalSpy stopped(runtime.stopped);
    runtime.start(stores, generation);
    NT_TRY_VERIFY(runtime.isReady());
    NT_COMPARE(outboxQuery(delivery, writeFault).toInt(), 1);
    NT_COMPARE(outboxQuery(historyFile, count).toInt(), refuseHistory ? 0 : 1);
    if (!refuseHistory) NT_COMPARE(outboxQuery(historyFile, first).toString(), listen);
    NT_COMPARE(outboxQuery(historyFile, pending).toInt(), 0);
    NT_COMPARE(outboxQuery(fx.paths.outboxPath, mappings).toInt(), grantReports && !refuseHistory ? 1 : 0);
    if (grantReports && !refuseHistory) {
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT listen_id FROM session_listens").toString(), listen);
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT session FROM session_listens").toString(), session);
        NT_COMPARE(outboxQuery(fx.paths.outboxPath, "SELECT connection_id FROM session_listens").toString(), connection);
    }
    runtime.shutdown();
    NT_TRY_COMPARE(stopped.size(), 1);
    NT_VERIFY(stopped.arg<0>(0));
}

void ExtensionLeasesReportingTest::connectionlessBarePlaybackCreatesFlaggableCoreRecording()
{
    HostFixture fx;
    const nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", fx.rootPath());
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    { std::error_code mkEc_; fs::create_directories(fx.paths.manifestDirs.front(), mkEc_); NT_VERIFY(!mkEc_); }

    const auto patchMetadataTitle = [&](const std::string &extId, const std::string &title) {
        const std::string scriptPath = fx.filePath("bin/" + extId + ".py");
        auto content = nt::readFile(scriptPath);
        if (!content) return false;
        const std::string anchor = "\"source_attribution\": \"Synthetic Provider Label\",\n";
        const std::string replacement = anchor + "            \"metadata\": {\"title\": \"" + title + "\"},\n";
        const std::size_t pos = content->find(anchor);
        if (pos == std::string::npos) return false;
        content->replace(pos, anchor.size(), replacement);
        return nt::writeFile(scriptPath, *content);
    };
    const auto addYtmManifestFields = [&](const std::string &extId) {
        const fs::path mfPath = fs::path(fx.paths.manifestDirs.front()) / (extId + ".extension.json");
        auto raw = nt::readFile(mfPath);
        if (!raw) return false;
        auto parsed = nj::parseJsonObject(*raw);
        if (!parsed) return false;
        auto manifest = std::move(*parsed);
        manifest["services"] = nj::Json::array({"youtube-music", "youtube"});
        manifest["service_items"] = nj::Json{{"recording", nj::Json{
            {"service", "youtube"}, {"item", "video"}, {"playable", true}}}};
        return nt::writeFile(mfPath, nj::dumpJson(manifest));
    };

    const std::string connlessId = "example.connectionless";
    const std::string connectedId = "example.connected";
    const std::string signedOutId = "example.signedout";
    const std::string connlessItem = "Abc_def-123";
    const std::string connectedItem = "ConnVid_001";
    NT_VERIFY(fx.addE1b(connlessId, {}, {"actions", "media.resolve"}, {}));
    NT_VERIFY(patchMetadataTitle(connlessId, "Connectionless synthetic track"));
    NT_VERIFY(addYtmManifestFields(connlessId));

    NT_VERIFY(fx.addE1b(connectedId, {}, {"actions", "connections", "media.resolve"}, {}, "acct-conn"));
    NT_VERIFY(patchMetadataTitle(connectedId, "Connected synthetic track"));
    NT_VERIFY(addYtmManifestFields(connectedId));

    NT_VERIFY(fx.addE1b(signedOutId, {}, {"actions", "connections", "media.resolve"}, {}, "acct-out"));
    NT_VERIFY(patchMetadataTitle(signedOutId, "Signed-out synthetic track"));
    NT_VERIFY(addYtmManifestFields(signedOutId));

    const auto generation = GenerationId::mint();
    const auto history = HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(history);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*history, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        NT_TRY_VERIFY(ready && *ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        NT_TRY_VERIFY(closed);
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline, [] { return new FakeBackend; });
    nt::SignalSpy stopped(runtime.stopped);
    runtime.start(stores, generation);
    NT_TRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    auto *host = app->extensionHost();
    NT_TRY_VERIFY(nj::getBool(
        host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready"));

    NT_VERIFY2(host->setEnabled(connlessId, true), host->lastError().c_str());
    NT_VERIFY2(host->setEnabled(connectedId, true), host->lastError().c_str());
    NT_VERIFY2(host->setEnabled(signedOutId, true), host->lastError().c_str());
    NT_VERIFY(nj::getBool(
        host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", connectedId}}), "ok"));
    std::string connectedAccount;
    NT_TRY_VERIFY(!(connectedAccount = host->activeConnectionId(connectedId)).empty());

    const auto declared = host->serviceRouting()->extension(connlessId);
    NT_VERIFY(declared.has_value());
    NT_VERIFY(!declared->usesConnections);
    NT_COMPARE(declared->primaryService(), std::string("youtube-music"));
    NT_VERIFY(declared->playableServiceItem().has_value());
    NT_VERIFY(host->activeConnectionId(connlessId).empty());

    const auto file = selectedDatabase(stores.profile(), generation, "core.sqlite");
    const auto queryId = [&](const std::string &ext, const std::string &acct, const std::string &svc,
                             const std::string &itemKind, const std::string &key, const std::string &recKind) {
        return outboxQuery(file, R"(SELECT COALESCE((SELECT public_id FROM ops_observation_identity
            WHERE scope = 1 AND extension = ? AND account = ? AND service = ? AND item = ?
              AND opaque_key = ? AND record_kind = ?), ''))",
            {ext, acct, svc, itemKind, key, recKind}).toString();
    };

    // Part 1: Connectionless bare playback commits under scope=1, account='@extension' with private-metadata/1,
    // accepted listing-of, zero identified-by, durable recording, and durable never_radio flag.
    Track connlessTrack;
    connlessTrack.path = MediaRef{connlessId, connlessItem}.toUri();
    NT_VERIFY(connlessTrack.extensionConnectionId.empty());
    NT_VERIFY(connlessTrack.extensionListingId.empty());
    NT_VERIFY(!connlessTrack.extensionListing.has_value());
    NT_VERIFY(!connlessTrack.localCatalogue.has_value());

    app->player()->resetQueue({connlessTrack});
    app->player()->playAt(0);
    NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(app->player()->currentTrack().title, "Connectionless synthetic track");
    NT_VERIFY(app->player()->activeSource().connectionId.empty());
    NT_VERIFY(app->player()->activeSource().listingId.empty());

    std::string recId;
    std::string lstId;
    NT_TRY_VERIFY((recId = queryId(connlessId, "@extension", "youtube", "video", connlessItem, "recording"))
                    .starts_with("recording_"));
    NT_TRY_VERIFY((lstId = queryId(connlessId, "@extension", "youtube-music", "video", connlessItem, "listing"))
                    .starts_with("listing_"));
    NT_COMPARE(outboxQuery(file, "SELECT count(*) FROM ops_observation_identity WHERE account = 'media'").toInt(), 0);
    NT_COMPARE(outboxQuery(file, "SELECT count(*) FROM ops_observation_identity WHERE scope = 0").toInt(), 0);

    {
        const auto held = CoreStore::open(history->corePath());
        NT_VERIFY(held);
        const auto recRow = held->find(recId);
        NT_VERIFY(recRow && *recRow);
        NT_COMPARE((*recRow)->kind, "recording");

        const auto lstRow = held->find(lstId);
        NT_VERIFY(lstRow && *lstRow);
        const auto lstBody = decodeRecord((*lstRow)->body);
        NT_COMPARE(std::string(textMember(lstBody, "scope")), "account");
        NT_COMPARE(std::string(textMember(lstBody, "service")), "youtube-music");
        NT_COMPARE(std::string(textMember(lstBody, "key")), connlessItem);
        NT_COMPARE(std::string(textMember(lstBody, "instance")),
                 connlessId + "/@extension/video/recording");

        const auto resolved = held->recordingForHeldListing(lstId);
        NT_VERIFY(resolved && resolved->has_value());
        NT_COMPARE(**resolved, recId);

        const auto linkHead = held->linkHeads({lstId, "listing-of", EntityTarget{recId}});
        NT_VERIFY(linkHead.has_value());
        NT_COMPARE(linkHead->state, LinkState::Accepted);

        const auto evCount = outboxQuery(file,
            "SELECT count(*) FROM record WHERE kind = 'evidence'").toInt();
        NT_VERIFY(evCount >= 1);
        const auto idByCount = outboxQuery(file,
            "SELECT count(*) FROM link_key WHERE relation = 'identified-by'").toInt();
        NT_COMPARE(idByCount, 0);
    }

    std::vector<std::string> changed;
    NT_VERIFY(app->setTrackFlagForSong(connlessTrack.path, "never_radio", true, &changed));
    NT_COMPARE(changed, std::vector<std::string>{connlessTrack.path});

    // Part 2 (Connected-extension control): A connected extension's bare playback lands on its active connection ID
    // and never on @extension; a signed-out connection-capable extension refuses admission instead of using @extension.
    Track connTrack;
    connTrack.path = MediaRef{connectedId, connectedItem}.toUri();
    app->player()->resetQueue({connTrack});
    app->player()->playAt(0);
    NT_TRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(app->player()->currentTrack().title, "Connected synthetic track");
    NT_TRY_VERIFY(queryId(connectedId, connectedAccount, "youtube", "video", connectedItem, "recording")
                    .starts_with("recording_"));
    NT_TRY_VERIFY(queryId(connectedId, connectedAccount, "youtube-music", "video", connectedItem, "listing")
                    .starts_with("listing_"));
    NT_COMPARE(outboxQuery(file,
        "SELECT count(*) FROM ops_observation_identity WHERE extension = ? AND account = '@extension'",
        {connectedId}).toInt(), 0);

    Track signedOutTrack;
    signedOutTrack.path = MediaRef{signedOutId, "OutVid_0001"}.toUri();
    signedOutTrack.title = "Signed-out synthetic track";
    const auto refused = host->prepareExtensionTrackObservation(signedOutTrack);
    NT_VERIFY(!refused.has_value());
    NT_COMPARE(outboxQuery(file,
        "SELECT count(*) FROM ops_observation_identity WHERE extension = ? AND account = '@extension'",
        {signedOutId}).toInt(), 0);

    runtime.shutdown();
    NT_TRY_COMPARE(stopped.size(), 1);
    NT_VERIFY(stopped.arg<0>(0));
}

// Exercises two helper processes, an account rotation, and 30+ Core read, enqueue,
// and link-proposal round trips without fixed sleeps (~2 s total).
void ExtensionLeasesReportingTest::listingOwnershipEnforcesPublicManifestAndAccountScope()
{
    const std::string ownerId = "example.owner";
    const std::string otherId = "example.other";
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(ownerId, {}, {"actions", "media.resolve"},
                      {"connections", "library.read", "library.command"}, "acct-A"));
    NT_VERIFY(fx.addE1b(otherId, {}, {"actions", "media.resolve"},
                      {"connections", "library.read", "library.command"}, "acct-other"));
    const auto setServices = [&](const std::string &extId, const nj::Json &services) {
        const fs::path mfPath = fs::path(fx.paths.manifestDirs.front()) / (extId + ".extension.json");
        auto raw = nt::readFile(mfPath);
        if (!raw) return false;
        auto parsed = nj::parseJsonObject(*raw);
        if (!parsed) return false;
        (*parsed)["services"] = services;
        return nt::writeFile(mfPath, nj::dumpJson(*parsed));
    };
    NT_VERIFY(setServices(ownerId, nj::Json::array({"youtube-music"})));
    NT_VERIFY(setServices(otherId, nj::Json::array({"qobuz"})));
    NT_VERIFY(fx.start());

    auto profile = AppPaths::Profile{};
    profile.root = canonicalOrString(fx.rootPath());
    profile.data = fx.filePath("core-data");
    profile.state = fx.filePath("core-state");
    profile.cache = fx.filePath("core-cache");
    profile.config = fx.filePath("core-config");
    for (const auto &d : {profile.data, profile.state, profile.cache, profile.config}) {
        const std::string qd = d;
        { std::error_code mkEc_; fs::create_directories(qd, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(::chmod(qd.c_str(), 0700) == 0);
    }
    const auto gen = GenerationId::mint();
    const auto corePath = CorePath::checked(profile, gen);
    const auto histPath = HistoryPath::checked(profile, gen);
    NT_VERIFY(corePath && histPath);

    std::optional<CoreResult<void>> ready;
    DomainCoordinator coordinator(*histPath, DomainOpen::InitializePair, [&](auto r) { ready = std::move(r); });
    NT_TRY_VERIFY(ready && *ready);
    fx.host->bindCatalogueOwner(coordinator);

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    Database library("ownership-library");
    PlaylistDatabase playlists("ownership-playlists");
    QueueSession session(player, library, playlists, *fx.settings, false);
    session.bindCore(coordinator);
    session.loadQueueState();
    fx.host->setQueueBridge({
        .currentQueue = [&] { return player.queue(); },
        .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
    });

    NT_VERIFY(fx.enableAndConnect(ownerId, {"connections", "library.read", "library.command"}));
    NT_VERIFY(fx.enableAndConnect(otherId, {"connections", "library.read", "library.command"}));
    const auto connAOpt = fx.activeConnection(ownerId);
    const auto connOtherOpt = fx.activeConnection(otherId);
    NT_VERIFY(connAOpt && connOtherOpt);
    const std::string connA = connAOpt->ref.id;

    const std::string recPubYtm = TypeId::mint("recording").format();
    const std::string lstPubYtm = TypeId::mint("listing").format();
    const std::string recPubQobuz = TypeId::mint("recording").format();
    const std::string lstPubQobuz = TypeId::mint("listing").format();
    const std::string recAcctA = TypeId::mint("recording").format();
    const std::string lstAcctA = TypeId::mint("listing").format();
    const std::string recBadInst = TypeId::mint("recording").format();
    const std::string lstBadInst = TypeId::mint("listing").format();
    const std::string recExtOwned = TypeId::mint("recording").format();
    const std::string lstExtOwned = TypeId::mint("listing").format();
    const std::string recTarget = TypeId::mint("recording").format();

    const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(cmd), [&](auto r) { out = std::move(r); });
        if (!req) return std::unexpected(req.error());
        if (!nt::waitFor([&] { return out.has_value(); }, 5000))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "timeout"});
        return *out;
    };

    {
        auto coreSnap = CoreStore::open(*corePath);
        NT_VERIFY(coreSnap);
        const auto install = coreSnap->installation();
        NT_VERIFY(install);
        const auto nowMs = static_cast<std::uint64_t>(currentEpochMs());
        auto makeAnchor = [](std::string_view eid) {
            auto m = object();
            setMember(m, "id", stringValue(eid));
            return encodeRecord(m);
        };
        auto makePublicListing = [](std::string_view lid, std::string_view service, std::string_view key) {
            auto m = object();
            setMember(m, "id", stringValue(lid));
            setMember(m, "scope", stringValue("public"));
            setMember(m, "service", stringValue(service));
            setMember(m, "key", stringValue(key));
            return encodeRecord(m);
        };
        auto makeAccountListing = [](std::string_view lid, std::string_view service,
                                     std::string_view key, std::string_view instance) {
            auto m = object();
            setMember(m, "id", stringValue(lid));
            setMember(m, "scope", stringValue("account"));
            setMember(m, "service", stringValue(service));
            setMember(m, "key", stringValue(key));
            setMember(m, "instance", stringValue(instance));
            return encodeRecord(m);
        };
        auto makeLink = [&](std::string_view from, std::string_view to) {
            auto m = object();
            setMember(m, "id", stringValue(TypeId::mint("link").format()));
            setMember(m, "origin", stringValue(install->writerOrigin));
            setMember(m, "from", stringValue(from));
            setMember(m, "relation", stringValue("listing-of"));
            setMember(m, "to", stringValue(to));
            setMember(m, "state", stringValue("accepted"));
            setMember(m, "at", Value{nowMs});
            setMember(m, "supersedes", Value{Value::Array{}});
            return encodeRecord(m);
        };

        AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        for (const auto &r : {recPubYtm, recPubQobuz, recAcctA, recBadInst, recExtOwned, recTarget})
            batch.records.push_back({RecordKind::Recording, makeAnchor(r)});
        batch.records.push_back({RecordKind::Listing, makePublicListing(lstPubYtm, "youtube-music", "ytm-pub-1")});
        batch.records.push_back({RecordKind::Listing, makePublicListing(lstPubQobuz, "qobuz", "qobuz-pub-1")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstAcctA, "youtube-music", "acct-a-1", ownerId + "/" + connA + "/video/recording")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstBadInst, "youtube-music", "bad-inst-1", ownerId + "/wrong-conn/video/recording")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstExtOwned, "youtube-music", "ext-own-1", ownerId + "/@extension/video/recording")});
        batch.records.push_back({RecordKind::Link, makeLink(lstPubYtm, recPubYtm)});
        batch.records.push_back({RecordKind::Link, makeLink(lstPubQobuz, recPubQobuz)});
        batch.records.push_back({RecordKind::Link, makeLink(lstAcctA, recAcctA)});
        batch.records.push_back({RecordKind::Link, makeLink(lstBadInst, recBadInst)});
        batch.records.push_back({RecordKind::Link, makeLink(lstExtOwned, recExtOwned)});
        const auto seeded = submitSync({TypeId::mint("ext").format(), std::move(batch), {}});
        NT_VERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());

        for (const auto &[rec, score] : std::array<std::pair<std::string, unsigned>, 4>{{
                 {recPubYtm, 85U}, {recPubQobuz, 75U}, {recAcctA, 90U}, {recExtOwned, 70U}}}) {
            const auto rated = submitSync({TypeId::mint("edit").format(),
                EditAnnotation{install->listener, rec, static_cast<std::int64_t>(nowMs), RatingEdit{score}}, {}});
            NT_VERIFY(rated.has_value());
        }
    }

    // Seed v30 account observation ownership rows for lstAcctA, lstBadInst, and lstExtOwned.
    {
        bool flushed = false;
        coordinator.flush(coordinator.aliveToken(), [&](bool) { flushed = true; });
        NT_TRY_VERIFY(flushed);
        const auto dbFile = corePath->filePath();
        const auto insertObs = [&](const std::string &acct, const std::string &key, const std::string &lid) {
            return outboxQuery(dbFile,
                "INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                "VALUES(1, ?, ?, 'youtube-music', 'video', ?, 'listing', ?)",
                {ownerId, acct, key, lid}).isValid();
        };
        NT_VERIFY(insertObs(connA, "acct-a-1", lstAcctA));
        NT_VERIFY(insertObs(connA, "bad-inst-1", lstBadInst));
        NT_VERIFY(insertObs("@extension", "ext-own-1", lstExtOwned));
    }

    // An accepted enqueue changes the live queue, and the queue session saves
    // it to Core after a debounce, advancing the frontier. Saving it first
    // keeps that write from landing between this read and the command.
    auto currentFrontier = [&]() -> std::int64_t {
        std::optional<bool> saved;
        session.flushCoreQueue([&](bool ok) { saved = ok; });
        if (!nt::waitFor([&] { return saved.has_value(); }, 5000) || !*saved) return -1;
        const auto snap = CoreStore::open(*corePath);
        if (!snap) return -1;
        const auto inst = snap->installation();
        return inst ? static_cast<std::int64_t>(inst->frontier) : -1;
    };
    int opSeq = 0;
    const auto errorCode = [](const nj::Json &reply) {
        return nj::getString(nj::getObjectOrEmpty(reply, "error"), "code");
    };
    const auto checkRead = [&](const std::string &ext, const std::string &listing, bool expectAllowed, int expectedScore = 0) {
        const auto src = fx.callAction(ext, "lib-read", {
            {"query", "sources"}, {"listings", nj::Json::array({listing})},
        });
        const auto pers = fx.callAction(ext, "lib-read", {
            {"query", "personal"}, {"listings", nj::Json::array({listing})},
        });
        if (expectAllowed) {
            NT_VERIFY2(src.contains("result"), nj::dumpJson(src).c_str());
            NT_VERIFY2(pers.contains("result"), nj::dumpJson(pers).c_str());
            const auto items = nj::getArrayOrEmpty(nj::getObjectOrEmpty(pers, "result"), "items");
            NT_COMPARE(items.size(), 1);
            NT_COMPARE(nj::getInt(nj::getObjectOrEmpty(items.front(), "rating"), "score"), expectedScore);
        } else {
            NT_COMPARE(errorCode(src), "scope_denied");
            NT_COMPARE(errorCode(pers), "scope_denied");
        }
    };
    const auto checkEnqueue = [&](const std::string &ext, const std::string &listing, bool expectAllowed) {
        const auto rev = currentFrontier();
        NT_VERIFY(rev >= 0);
        const auto reply = fx.callAction(ext, "lib-command", {
            {"operation_id", "op-enq-" + std::to_string(++opSeq)},
            {"command", "enqueue"},
            {"expected_revision", rev},
            {"args", nj::Json{{"items", nj::Json::array({nj::Json{
                {"item", "item-" + std::to_string(opSeq)},
                {"listing", listing},
                {"title", "Owned Check"},
            }})}}},
        });
        if (expectAllowed) {
            NT_VERIFY2(reply.contains("result"), nj::dumpJson(reply).c_str());
        } else {
            NT_COMPARE(errorCode(reply), "scope_denied");
        }
    };
    const auto checkProposeLink = [&](const std::string &ext, const std::string &listing, bool expectAllowed) {
        const auto rev = currentFrontier();
        NT_VERIFY(rev >= 0);
        const auto reply = fx.callAction(ext, "lib-command", {
            {"operation_id", "op-link-" + std::to_string(++opSeq)},
            {"command", "propose-link"},
            {"expected_revision", rev},
            {"args", nj::Json{
                {"listing", listing},
                {"recording", recTarget},
                {"evidence", nj::Json{{"isrc", "GBARL9300135"}, {"confidence", 90}}},
            }},
        });
        if (expectAllowed) {
            NT_VERIFY2(reply.contains("result"), nj::dumpJson(reply).c_str());
        } else {
            NT_COMPARE(errorCode(reply), "scope_denied");
        }
    };

    // 1. example.owner under connA:
    //    - public youtube-music (declared): allowed across read, enqueue, propose-link
    //    - public qobuz (undeclared): scope_denied across all three
    //    - account lstAcctA (exact owner + consistent instance): allowed across all three
    //    - account lstBadInst (inconsistent instance): scope_denied across all three
    //    - @extension lstExtOwned (same extension): allowed across all three
    checkRead(ownerId, lstPubYtm, true, 85);
    checkEnqueue(ownerId, lstPubYtm, true);
    checkProposeLink(ownerId, lstPubYtm, true);

    checkRead(ownerId, lstPubQobuz, false);
    checkEnqueue(ownerId, lstPubQobuz, false);
    checkProposeLink(ownerId, lstPubQobuz, false);

    checkRead(ownerId, lstAcctA, true, 90);
    checkEnqueue(ownerId, lstAcctA, true);
    checkProposeLink(ownerId, lstAcctA, true);

    checkRead(ownerId, lstBadInst, false);
    checkEnqueue(ownerId, lstBadInst, false);
    checkProposeLink(ownerId, lstBadInst, false);

    checkRead(ownerId, lstExtOwned, true, 70);
    checkEnqueue(ownerId, lstExtOwned, true);
    checkProposeLink(ownerId, lstExtOwned, true);

    // 2. example.other (declares only qobuz):
    //    - public qobuz: allowed across all three
    //    - public youtube-music: scope_denied across all three
    //    - example.owner's @extension listing: scope_denied across all three
    checkRead(otherId, lstPubQobuz, true, 75);
    checkEnqueue(otherId, lstPubQobuz, true);
    checkProposeLink(otherId, lstPubQobuz, true);

    checkRead(otherId, lstPubYtm, false);
    checkEnqueue(otherId, lstPubYtm, false);
    checkProposeLink(otherId, lstPubYtm, false);

    checkRead(otherId, lstExtOwned, false);
    checkEnqueue(otherId, lstExtOwned, false);
    checkProposeLink(otherId, lstExtOwned, false);

    // 3. Account-switch control: switch example.owner from acct-A (connA) to acct-B (connB).
    //    Declared public youtube-music remains authorized across all three surfaces, while
    //    Account A's private listing becomes scope_denied across all three.
    fx.callAction(ownerId, "switch-account", {{"account", "acct-B"}});
    NT_TRY_VERIFY(fx.activeConnection(ownerId) && fx.activeConnection(ownerId)->ref.id != connA);

    checkRead(ownerId, lstPubYtm, true, 85);
    checkEnqueue(ownerId, lstPubYtm, true);
    checkProposeLink(ownerId, lstPubYtm, true);

    checkRead(ownerId, lstAcctA, false);
    checkEnqueue(ownerId, lstAcctA, false);
    checkProposeLink(ownerId, lstAcctA, false);

    bool closed = false;
    coordinator.close([&] { closed = true; });
    NT_TRY_VERIFY(closed);
    NT_VERIFY(fx.close());
}

void ExtensionLeasesReportingTest::outboxDurabilityLocalFailureStopsAdmissionUpstreamOutageContinues()
{
    // Part A: Failed local outbox storage MUST stop admission of new reportable playback.
    {
        HostFixture badStore;
        NT_VERIFY(badStore.dir.isValid());
        NT_VERIFY(badStore.addE1b("example.storefail"));
        NT_VERIFY(badStore.start());
        NT_VERIFY(badStore.host->setEnabled("example.storefail", true));
        NT_VERIFY(badStore.close());

        // The approved provider restarts with a path that cannot hold the outbox.
        badStore.paths.outboxPath = badStore.filePath("unavailable.sqlite");
        { std::error_code mkEc_; fs::create_directories(badStore.paths.outboxPath, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(badStore.start(/*expectStorageReady=*/false));
        NT_TRY_COMPARE(badStore.host->serviceRouting()->connectionStorage(),
                     ServiceRoutingTable::ConnectionStorage::Unavailable);
        NT_VERIFY(!badStore.host->isStorageHealthy());
        std::string err;
        NT_VERIFY(!badStore.host->canAdmitReportablePlayback("example.storefail", &err));
        NT_VERIFY(!err.empty());

        auto *backend = new FakeBackend();
        PlayerCore player(backend);
        player.setMediaResolver(&badStore.host->resolver());
        nt::SignalSpy skipped(player.trackStartSkipped);
        player.resetQueue({makeExtTrack("example.storefail", "item-1")});
        player.playAt(0);
        NT_VERIFY(nt::waitFor([&] { return skipped.count() == 1; }, 5000));
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(backend->playUrls.empty());
    }

    // Part B: Upstream outage / helper crash NEVER stops active playback; outbox preserves rows;
    //         output switch keeps logical session; gapless transition suppresses spurious seek;
    //         listen correlation attaches listen_id cleanly.
    const std::string id = "example.outage";
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id, "no-ack"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    std::vector<PlaybackSessionEvent> capturedEvents;
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
        capturedEvents.push_back(ev);
        fx.host->recordSessionEvent(ev);
    });

    player.resetQueue({
        makeExtTrack(id, "item-1", "Song 1"),
        makeExtTrack(id, "item-2", "Song 2"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing;
    }, 5000));

    backend->advancePosition(20);
    const std::string sessionId = player.currentPlaybackSessionId();
    NT_VERIFY(!sessionId.empty());
    NT_WAIT(40);
    backend->advancePosition(60);

    // Correlate completed listen with active outbox session.
    const std::string listenId = TypeId::mint("listen").format();
    player.attachListenId(sessionId, listenId);
    auto corrOk = std::make_shared<std::optional<bool>>();
    fx.host->correlateSessionListen(id, sessionId, listenId, {},
        player.currentOccurrenceId(), player.activeSource().connectionId,
        [corrOk](bool ok, std::string) { *corrOk = ok; });
    NT_VERIFY(nt::waitFor([corrOk] { return corrOk->has_value() && **corrOk; }, 5000));

    // Output switch keeps the exact same logical sessionId and emits no EndReason::Replaced.
    player.resumeCurrentAfterOutputSwitch(0, 60, true);
    NT_COMPARE(player.currentPlaybackSessionId(), sessionId);
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    for (const auto &ev : capturedEvents) {
        NT_VERIFY(ev.endReason != PlaybackSessionEvent::EndReason::Replaced);
    }

    // Crash the helper mid-song -> active playback MUST NOT stop!
    fx.callAction(id, "crash", {});
    NT_VERIFY(nt::waitFor([&] { return fx.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id, /*unackedOnly=*/true).size() >= 1; }, 5000));

    // Gapless transition: trailing outgoing sample followed by successor 0ms MUST NOT spurious seeked!
    player.stop();
    capturedEvents.clear();
    Track localA; localA.path = "/tmp/local-a.flac"; localA.title = "A"; localA.durationMs = 10000;
    Track localB; localB.path = "/tmp/local-b.flac"; localB.title = "B"; localB.durationMs = 10000;
    player.setPathResolver([](const Track &t) { return t.path; });
    player.resetQueue({localA, localB});
    player.playAt(0);
    backend->advancePosition(9500);
    backend->triggerGaplessAdvance();
    // Stale outgoing trailing position (9800ms) then real successor baseline (50ms) and steady progress: zero seeked events!
    backend->advancePosition(9800);
    backend->advancePosition(50);
    backend->advancePosition(80);
    const bool hadSpuriousSeek = std::ranges::any_of(capturedEvents, [](const PlaybackSessionEvent &ev) {
        return ev.kind == PlaybackSessionEvent::Kind::Seeked;
    });
    NT_VERIFY(!hadSpuriousSeek);
    // Real user seek DOES Seeked.
    player.seekTo(5000);
    const bool hadRealSeek = std::ranges::any_of(capturedEvents, [](const PlaybackSessionEvent &ev) {
        return ev.kind == PlaybackSessionEvent::Kind::Seeked;
    });
    NT_VERIFY(hadRealSeek);
}

void ExtensionLeasesReportingTest::disableBehaviorAndBoundedShutdown()
{
    const std::string id = "example.disable";
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id, "no-ack"));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setPathResolver([](const Track &t) { return t.path; });
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // Start provider playback -> helper running, active lease held, events unacked in outbox.
    player.resetQueue({makeExtTrack(id, "item-1", "Provider Song")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->advancePosition(20);
    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id, true).size() >= 1; }, 5000));
    const std::int64_t helperPid = std::strtoll(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / "pid").string())).c_str(), nullptr, 10);
    NT_VERIFY(helperPid > 0);
    const std::ptrdiff_t launchesBeforeDisable = std::ranges::count(readRawFile((fs::path(fx.stateDir(id)) / "launches").string()), '\n');

    // Disabling with backlog without acknowledge_backlog fails.
    NT_VERIFY(!fx.host->setEnabled(id, false, /*acknowledgeBacklog=*/false));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);

    // Disabling with acknowledge_backlog: ends affected provider playback, records final Disabled event locally,
    // releases active leases, stops helper within bounded time, preserves outbox without re-contacting helper.
    NT_VERIFY(fx.host->setEnabled(id, false, /*acknowledgeBacklog=*/true));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    NT_VERIFY(nt::waitFor([&] { return ::kill(static_cast<pid_t>(helperPid), 0) != 0; }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &ev : fx.outboxEvents(id, true))
            if (nj::getString(ev, "reason") == "disabled") return true;
        return false;
    }, 5000));
    // New work rejected and disabled helper NOT relaunched.
    NT_COMPARE(std::ranges::count(readRawFile((fs::path(fx.stateDir(id)) / ("launches")).string()), '\n'), launchesBeforeDisable);
    NT_COMPARE(fx.stateOf(id), std::optional{ExtensionStatus::State::Disabled});

    // Unrelated local playback continues uninterrupted when an extension is disabled.
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    Track localTrack;
    localTrack.path = "/tmp/unrelated-local.flac";
    localTrack.title = "Local Song";
    player.resetQueue({localTrack});
    player.playAt(0);
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(fx.host->setEnabled(id, false, /*acknowledgeBacklog=*/true));
    NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(player.currentTrack().path, localTrack.path);
    player.stop();

    // Bounded shutdown: re-enable, start helper, shut down cleanly; no post-exit helper process,
    // and unacknowledged rows remain retained on restart (never fabricated upstream ack).
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    const std::int64_t secondPid = std::strtoll(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / "pid").string())).c_str(), nullptr, 10);
    NT_VERIFY(secondPid > 0);
    const std::size_t unackedBeforeShutdown = fx.outboxEvents(id, true).size();
    NT_VERIFY(unackedBeforeShutdown >= 2);
    bool clean = false;
    player.setMediaResolver(nullptr);
    NT_VERIFY(fx.close(std::chrono::milliseconds(2000), &clean));
    NT_VERIFY(clean);
    NT_VERIFY(nt::waitFor([&] { return ::kill(static_cast<pid_t>(secondPid), 0) != 0; }, 5000));
    // Reopen outbox: every unacknowledged row is still unacknowledged!
    NT_VERIFY(fx.start());
    NT_COMPARE(fx.outboxEvents(id, true).size(), unackedBeforeShutdown);
}

void ExtensionLeasesReportingTest::libraryReadAndCommandTypedScopedAndIdempotent()
{
    const std::string id = "example.lib";
    const std::string foreignId = "example.foreign";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());

    // Initialize an isolated Core + History DomainCoordinator pair in fx.dir.
    const std::string canonicalRoot = canonicalOrString(fx.rootPath());
    AppPaths::Profile profile;
    profile.root = canonicalRoot;
    profile.data = (fs::path(canonicalRoot) / ("core-data")).string();
    profile.state = (fs::path(canonicalRoot) / ("core-state")).string();
    profile.cache = (fs::path(canonicalRoot) / ("core-cache")).string();
    profile.config = (fs::path(canonicalRoot) / ("core-config")).string();
    for (const auto &d : {profile.data, profile.state, profile.cache, profile.config}) {
        const std::string qd = d;
        { std::error_code mkEc_; fs::create_directories(qd, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(::chmod(qd.c_str(), 0700) == 0);
    }
    const auto gen = GenerationId::mint();
    const auto corePathRes = CorePath::checked(profile, gen);
    NT_VERIFY2(corePathRes.has_value(), corePathRes ? "" : corePathRes.error().detail.c_str());
    const auto histPathRes = HistoryPath::checked(profile, gen);
    NT_VERIFY2(histPathRes.has_value(), histPathRes ? "" : histPathRes.error().detail.c_str());

    std::optional<CoreResult<void>> coordReady;
    DomainCoordinator coordinator(*histPathRes, DomainOpen::InitializePair,
        [&](CoreResult<void> res) { coordReady = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return coordReady.has_value(); }, 5000));
    NT_VERIFY(coordReady->has_value());
    fx.host->bindCatalogueOwner(coordinator);

    const std::string ownedListing = TypeId::mint("listing").format();
    const std::string foreignListing = TypeId::mint("listing").format();
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    Database library("fixture-library");
    PlaylistDatabase playlists("fixture-playlists");
    QueueSession session(player, library, playlists, *fx.settings, false);
    session.bindCore(coordinator);
    session.loadQueueState();
    Track localRow; localRow.path = "/fixture/private-local.flac"; localRow.title = "Private Local";
    Track foreignRow = makeExtTrack(foreignId, "foreign-item", "Foreign Track");
    Track ambiguous = makeExtTrack(id, "ambiguous", "Ambiguous", foreignListing);
    player.resetQueue({localRow, foreignRow, ambiguous});
    fx.host->setQueueBridge({
        .currentQueue = [&] { return player.queue(); },
        .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
    });

    // Enable with connections only first (NO library.read / library.command / library.files).
    NT_VERIFY(fx.enableAndConnect(id, {"connections"}));
    const auto conn = fx.activeConnection(id);
    NT_VERIFY(conn.has_value());
    const std::string connId = conn->ref.id;

    // Seed Core with:
    // - ownedListing (instance: example.lib/<connId>/track/recording) -> accepted listing-of -> rec1
    // - file1 (locator: /music/secret/track1.flac) -> accepted file-of -> rec1
    // - foreignListing (instance: example.foreign/other-conn/track/recording) -> accepted listing-of -> rec2
    // - rec1 rating=80, preference=like; rec2 rating=60
    const std::string rec1 = TypeId::mint("recording").format();
    const std::string rec2 = TypeId::mint("recording").format();
    const std::string file1 = TypeId::mint("file").format();

    const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> r) { out = std::move(r); });
        if (!req) return std::unexpected(req.error());
        if (!nt::waitFor([&] { return out.has_value(); }, 5000))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Timed out waiting for coordinator"});
        return *out;
    };

    {
        auto coreSnap = CoreStore::open(*corePathRes);
        NT_VERIFY(coreSnap.has_value());
        const auto install = coreSnap->installation();
        NT_VERIFY(install.has_value());
        const auto nowMs = static_cast<std::uint64_t>(currentEpochMs());

        auto makeAnchor = [](std::string_view entityId) {
            auto m = object();
            setMember(m, "id", stringValue(entityId));
            return encodeRecord(m);
        };
        auto makeListing = [](std::string_view listingId, std::string_view instance, std::string_view key) {
            auto m = object();
            setMember(m, "id", stringValue(listingId));
            setMember(m, "scope", stringValue("account"));
            setMember(m, "service", stringValue("synthetic"));
            setMember(m, "key", stringValue(key));
            setMember(m, "instance", stringValue(instance));
            return encodeRecord(m);
        };
        auto makeFile = [](std::string_view fileId, std::string_view locator) {
            auto m = object();
            setMember(m, "id", stringValue(fileId));
            setMember(m, "locator", stringValue(locator));
            return encodeRecord(m);
        };
        auto makeAcceptedLink = [&](std::string_view from, std::string_view rel, std::string_view to) {
            auto m = object();
            setMember(m, "id", stringValue(TypeId::mint("link").format()));
            setMember(m, "origin", stringValue(install->writerOrigin));
            setMember(m, "from", stringValue(from));
            setMember(m, "relation", stringValue(rel));
            setMember(m, "to", stringValue(to));
            setMember(m, "state", stringValue("accepted"));
            setMember(m, "at", Value{nowMs});
            setMember(m, "supersedes", Value{Value::Array{}});
            return encodeRecord(m);
        };

        AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        batch.records.push_back({RecordKind::Recording, makeAnchor(rec1)});
        batch.records.push_back({RecordKind::Recording, makeAnchor(rec2)});
        batch.records.push_back({RecordKind::Listing, makeListing(ownedListing,
            id + "/" + connId + "/track/recording", "k1")});
        batch.records.push_back({RecordKind::Listing, makeListing(foreignListing,
            foreignId + "/foreign-conn/track/recording", "k2")});
        batch.records.push_back({RecordKind::File, makeFile(file1, "/music/secret/track1.flac")});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(ownedListing, "listing-of", rec1)});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(file1, "file-of", rec1)});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(foreignListing, "listing-of", rec2)});
        const auto seeded = submitSync({TypeId::mint("ext").format(), std::move(batch), {}});
        NT_VERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());

        const auto rate1 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec1, static_cast<std::int64_t>(nowMs), RatingEdit{80U}}, {}});
        NT_VERIFY(rate1.has_value());
        const auto pref1 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec1, static_cast<std::int64_t>(nowMs), PreferenceEdit{Preference::Like}}, {}});
        NT_VERIFY(pref1.has_value());
        const auto rate2 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec2, static_cast<std::int64_t>(nowMs), RatingEdit{60U}}, {}});
        NT_VERIFY(rate2.has_value());
    }

    // 1. Without library.read / library.command grants, both are refused with capability_denied.
    const auto deniedRead = fx.callAction(id, "lib-read", {{"query", "sources"}});
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(deniedRead, "error"), "code"), "capability_denied");
    const auto deniedCmd = fx.callAction(id, "lib-command", {
        {"operation_id", "op-denied"}, {"command", "enqueue"}, {"expected_revision", 0},
        {"args", nj::Json{{"items", nj::Json::array({nj::Json{{"item", "x"}, {"title", "X"}}})}}},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(deniedCmd, "error"), "code"), "capability_denied");

    // 2. Grant library.read + library.command (WITHOUT library.files).
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "library.read", "library.command"}));

    // Keep the live fallback in use until the bounded-read witnesses finish.
    const auto finishReadFixture = session.beginExtensionEnqueue(false);
    const auto fallback = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}});
    NT_VERIFY(fallback.contains("result"));
    NT_VERIFY(nj::getArrayOrEmpty(nj::getObjectOrEmpty(fallback, "result"), "items").empty());

    const std::vector<Track> originalQueue = player.queue();
    auto large = makeExtTrack(id, "large", repeatStr("\xe7\x95\x8c", 12000));
    large.extensionConnectionId = fx.activeConnection(id)->ref.id;
    std::vector<Track> queue(128, ambiguous);
    queue.insert(queue.end(), 64, large);
    player.resetQueue(queue);
    const auto pageLog = (fs::path(fx.stateDir(id)) / ("library-pages.jsonl")).string();
    const nj::Json queueRead{{"query", "queue-occurrences"}, {"limit", 64}, {"_capture", true}};
    fx.callAction(id, "lib-read", queueRead);
    NT_COMPARE(readJsonl(pageLog).size(), 1);
    const auto emptyPage = nj::getObjectOrEmpty(readJsonl(pageLog).back(), "result");
    NT_VERIFY(nj::getArrayOrEmpty(emptyPage, "items").empty());
    NT_VERIFY(!nj::getString(emptyPage, "next").empty());
    auto continuation = queueRead;
    continuation["cursor"] = nj::getValue(emptyPage, "next");
    fx.callAction(id, "lib-read", continuation);
    NT_COMPARE(readJsonl(pageLog).size(), 2);
    const auto bigPage = nj::getObjectOrEmpty(readJsonl(pageLog).back(), "result");
    const auto bigItems = nj::getArrayOrEmpty(bigPage, "items");
    NT_VERIFY(!bigItems.empty() && bigItems.size() < 64);
    NT_VERIFY(nj::dumpJson(bigPage).size() < 530 * 1024);
    NT_VERIFY(!nj::getString(bigPage, "next").empty());
    const auto canceledRead = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"_cancel", true}});
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(canceledRead, "error"), "code"), "canceled");
    player.resetQueue(originalQueue);
    finishReadFixture(nullptr);
    auto saved = std::make_shared<std::optional<bool>>();
    session.flushCoreQueue([saved](bool ok) { *saved = ok; });
    NT_VERIFY(nt::waitFor([saved] { return saved->value_or(false); }));

    // Raw SQL / invalid query refused.
    const auto badQuery = fx.callAction(id, "lib-read", {{"query", "SELECT * FROM entity"}});
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(badQuery, "error"), "code"), "invalid_library_request");

    // sources on owned listing returns file1 WITHOUT locator.
    const auto srcNoFiles = fx.callAction(id, "lib-read", {
        {"query", "sources"}, {"listings", nj::Json::array({ownedListing})},
    });
    NT_VERIFY(srcNoFiles.contains("result"));
    const auto srcItems = nj::getArrayOrEmpty(nj::getObjectOrEmpty(srcNoFiles, "result"), "items");
    bool sawFile1WithoutLocator = false;
    for (const auto &v : srcItems) {
        const auto obj = v;
        if (nj::getString(obj, "source") == file1) {
            NT_VERIFY(!obj.contains("locator"));
            sawFile1WithoutLocator = true;
        }
        NT_VERIFY(nj::getString(obj, "source") != foreignListing);
    }
    NT_VERIFY(sawFile1WithoutLocator);

    // Requesting file locators without library.files fails with capability_denied.
    const auto deniedFiles = fx.callAction(id, "lib-read", {
        {"query", "sources"},
        {"listings", nj::Json::array({ownedListing})},
        {"include_file_locators", true},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(deniedFiles, "error"), "code"), "capability_denied");

    // Querying foreign listing fails with scope_denied.
    const auto foreignSrc = fx.callAction(id, "lib-read", {
        {"query", "sources"}, {"listings", nj::Json::array({foreignListing})},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(foreignSrc, "error"), "code"), "scope_denied");

    // personal on owned listing returns rating=80 & preference=like; unowned rec2 fails with scope_denied.
    const auto persOwned = fx.callAction(id, "lib-read", {
        {"query", "personal"}, {"listings", nj::Json::array({ownedListing})},
    });
    NT_VERIFY(persOwned.contains("result"));
    const auto persItems = nj::getArrayOrEmpty(nj::getObjectOrEmpty(persOwned, "result"), "items");
    NT_COMPARE(persItems.size(), 1);
    NT_COMPARE(nj::getInt(nj::getObjectOrEmpty(persItems.front(), "rating"), "score"), 80);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(persItems.front(), "preference"), "value"), "like");

    const auto persForeign = fx.callAction(id, "lib-read", {
        {"query", "personal"}, {"subjects", nj::Json::array({rec2})},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(persForeign, "error"), "code"), "scope_denied");

    // 3. library.command enqueue: revision precondition, artwork & attribution propagation, URL refusal.
    const std::int64_t rev0 = nj::getInt64(nj::getObjectOrEmpty(persOwned, "result"), "revision");
    const auto staleEnqueue = fx.callAction(id, "lib-command", {
        {"operation_id", "op-stale"}, {"command", "enqueue"}, {"expected_revision", rev0 + 99},
        {"args", nj::Json{{"items", nj::Json::array({nj::Json{{"item", "q1"}, {"title", "Q1"}}})}}},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(staleEnqueue, "error"), "code"), "stale_revision");

    const auto urlEnqueue = fx.callAction(id, "lib-command", {
        {"operation_id", "op-url"}, {"command", "enqueue"}, {"expected_revision", rev0},
        {"args", nj::Json{{"items", nj::Json::array({nj::Json{
            {"item", "https://evil.example/stream"}, {"title", "Evil"}}})}}},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(urlEnqueue, "error"), "code"), "invalid_library_request");

    const nj::Json enqueuePayload{
        {"operation_id", "op-enq-1"}, {"command", "enqueue"}, {"expected_revision", rev0},
        {"args", nj::Json{{"items", nj::Json::array({
            nj::Json{{"item", "q1"}, {"listing", ownedListing},
                        {"title", "Enqueued 1"}, {"artist", "Art 1"},
                        {"source_attribution", "Label One"},
                        {"artwork", nj::Json{{"ref", "art-q1"}, {"sha256", std::string(64, 'b')},
                                                   {"width", 500}, {"height", 500}}}},
            nj::Json{{"item", "q2"}, {"title", "Enqueued 2"}, {"artist", "Art 2"}},
        })}}},
    };
    // Cancel through the wire after the production coordinator reports the
    // commit, before the command's live projection callback can execute.
    const auto cancelMarker = (fs::path(fx.stateDir(id)) / ("cancel-enqueue")).string();
    const auto cancelReply = (fs::path(fx.stateDir(id)) / ("enqueue-cancel-reply")).string();
    bool canceledAtCommit = false;
    coordinator.observeQueueChanges(coordinator.aliveToken(), [&](bool snapshots) {
        if (snapshots || canceledAtCommit) return;
        NT_VERIFY(touchFile(cancelMarker));
        NT_VERIFY(nt::waitFor([&] { return nt::fileExists(cancelReply); }, 1800));
        canceledAtCommit = true;
        // A native save can run here while the durable append is waiting to
        // reach the player. It must wait until the new rows join the live copy.
        session.saveQueueState();
    });
    auto canceledPayload = enqueuePayload;
    canceledPayload["_cancel_after_commit"] = true;
    const auto canceled = fx.callAction(id, "lib-command", canceledPayload);
    NT_VERIFY(canceledAtCommit);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(canceled, "error"), "code"), "canceled");
    NT_COMPARE(player.queue().size(), 5);
    const auto replay = fx.callAction(id, "lib-command", enqueuePayload);
    NT_VERIFY2(replay.contains("result"), nj::dumpJson(replay).c_str());
    const auto enqRes = nj::getObjectOrEmpty(replay, "result");
    NT_VERIFY(nj::getBool(enqRes, "replayed"));
    const auto occIds = nj::getArrayOrEmpty(enqRes, "occurrences");
    NT_COMPARE(occIds.size(), 2);
    NT_COMPARE(player.queue().size(), 5);
    NT_COMPARE(player.queue().at(3).queueOccurrenceId, nj::getStringOr(occIds.at(0)));
    NT_COMPARE(player.queue().at(3).extensionArtworkRef, "art-q1");
    NT_COMPARE(player.queue().at(3).sourceAttribution, "Label One");
    NT_COMPARE(player.queue().at(4).queueOccurrenceId, nj::getStringOr(occIds.at(1)));
    saved->reset();
    session.flushCoreQueue([saved](bool ok) { *saved = ok; });
    NT_VERIFY(nt::waitFor([saved] { return saved->value_or(false); }));
    {
        const auto store = CoreStore::open(*corePathRes);
        NT_VERIFY(store.has_value());
        const auto current = store->currentQueue();
        NT_VERIFY(current && *current);
        NT_COMPARE((*current)->occurrences.size(), 5);
    }

    // queue-occurrences read with limit=1 + cursor paging returns ONLY our 2 owned occurrences (excludes local & foreign).
    const auto page1 = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"limit", 1}});
    NT_VERIFY(page1.contains("result"));
    const auto p1Res = nj::getObjectOrEmpty(page1, "result");
    NT_COMPARE(nj::getArrayOrEmpty(p1Res, "items").size(), 1);
    NT_COMPARE(nj::getString(nj::getArrayOrEmpty(p1Res, "items").front(), "occurrence"), nj::getStringOr(occIds.at(0)));
    const std::string cursor1 = nj::getString(p1Res, "next");
    NT_VERIFY(!cursor1.empty());

    const auto page2 = fx.callAction(id, "lib-read", {
        {"query", "queue-occurrences"}, {"limit", 1}, {"cursor", cursor1},
    });
    const auto p2Res = nj::getObjectOrEmpty(page2, "result");
    NT_COMPARE(nj::getArrayOrEmpty(p2Res, "items").size(), 1);
    NT_COMPARE(nj::getString(nj::getArrayOrEmpty(p2Res, "items").front(), "occurrence"), nj::getStringOr(occIds.at(1)));
    NT_VERIFY(nj::getValue(p2Res, "next").is_null());

    // Reusing consumed cursor returns stale_cursor.
    const auto reusedCursor = fx.callAction(id, "lib-read", {
        {"query", "queue-occurrences"}, {"limit", 1}, {"cursor", cursor1},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(reusedCursor, "error"), "code"), "stale_cursor");

    // 4. library.command propose-link: lands strictly as Candidate with evidence, NEVER auto-accepted!
    const std::int64_t rev1 = nj::getInt64(p2Res, "revision");
    const nj::Json proposePayload{
        {"operation_id", "op-link-1"}, {"command", "propose-link"}, {"expected_revision", rev1},
        {"args", nj::Json{
            {"listing", ownedListing},
            {"recording", rec2},
            {"evidence", nj::Json{{"isrc", "USRC17607839"}, {"confidence", 95}}},
        }},
    };
    const auto propOk = fx.callAction(id, "lib-command", proposePayload);
    NT_VERIFY2(propOk.contains("result"), nj::dumpJson(propOk).c_str());
    const auto propRes = nj::getObjectOrEmpty(propOk, "result");
    NT_COMPARE(nj::getString(propRes, "state"), "candidate");
    NT_COMPARE(nj::getBool(propRes, "replayed"), false);
    const std::string mintedLink = nj::getString(propRes, "link");
    const std::string mintedEvidence = nj::getString(propRes, "evidence");
    NT_VERIFY(mintedLink.starts_with("link_"));
    NT_VERIFY(mintedEvidence.starts_with("evidence_"));

    // Verify in Core directly: LinkState::Candidate, and NOT in accepted recordingSources(rec2).
    {
        auto coreSnap = CoreStore::open(*corePathRes);
        NT_VERIFY(coreSnap.has_value());
        const auto heads = coreSnap->linkHeads({ownedListing, "listing-of", EntityTarget{rec2}});
        NT_VERIFY(heads.has_value());
        NT_COMPARE(heads->state, LinkState::Candidate);
        const auto sources = coreSnap->recordingSources(rec2);
        NT_VERIFY(sources.has_value());
        for (const auto &s : *sources) NT_VERIFY(s.id != ownedListing);
    }

    // Exact replay returns replayed=true with identical link/evidence.
    const auto replayProp = fx.callAction(id, "lib-command", proposePayload);
    NT_VERIFY(replayProp.contains("result"));
    NT_COMPARE(nj::getBool(nj::getObjectOrEmpty(replayProp, "result"), "replayed"), true);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(replayProp, "result"), "link"), mintedLink);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(replayProp, "result"), "evidence"), mintedEvidence);

    // Changed payload under same operation_id fails with command_conflict.
    nj::Json conflictPayload = proposePayload;
    auto cArgs = nj::getObjectOrEmpty(conflictPayload, "args");
    cArgs["evidence"] = nj::Json{{"isrc", "DIFFERENT"}};
    conflictPayload["args"] = cArgs;
    const auto conflictRes = fx.callAction(id, "lib-command", conflictPayload);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(conflictRes, "error"), "code"), "command_conflict");

    // propose-link on foreign listing fails with scope_denied.
    const auto rev2 = nj::getInt64(propRes, "revision");
    const auto foreignLink = fx.callAction(id, "lib-command", {
        {"operation_id", "op-foreign-link"}, {"command", "propose-link"}, {"expected_revision", rev2},
        {"args", nj::Json{
            {"listing", foreignListing},
            {"recording", rec1},
            {"evidence", nj::Json{{"note", "nope"}}},
        }},
    });
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(foreignLink, "error"), "code"), "scope_denied");

    // 5. Grant optional-only library.files -> file locators now returned when requested!
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "library.read", "library.command", "library.files"}));
    const auto srcWithFiles = fx.callAction(id, "lib-read", {
        {"query", "sources"},
        {"listings", nj::Json::array({ownedListing})},
        {"include_file_locators", true},
    });
    NT_VERIFY(srcWithFiles.contains("result"));
    bool sawLocator = false;
    for (const auto &v : nj::getArrayOrEmpty(nj::getObjectOrEmpty(srcWithFiles, "result"), "items")) {
        const auto obj = v;
        if (nj::getString(obj, "source") == file1) {
            NT_COMPARE(nj::getString(obj, "locator"), "/music/secret/track1.flac");
            sawLocator = true;
        }
    }
    NT_VERIFY(sawLocator);

    const auto coreFile = selectedDatabase(profile, gen, "core.sqlite");
    const std::string listingBodyQuery = "SELECT body FROM record WHERE rid=(SELECT rid FROM identity WHERE public_id=?)";
    const std::string updateListing = "UPDATE record SET body=? WHERE rid=(SELECT rid FROM identity WHERE public_id=?)";
    const auto ownedId = ownedListing;
    {
        const auto originalBody = outboxQuery(coreFile, listingBodyQuery, {ownedId}).toBytes();
        NT_VERIFY(!originalBody.empty());
        NT_VERIFY(outboxQuery(coreFile, updateListing, {SqlArg::blob(std::string(65 * 1024, '\0')), ownedId}).isValid());
        auto restoreListing = nt::makeScopeGuard([&] { outboxQuery(coreFile, updateListing, {SqlArg::blob(originalBody), ownedId}); });
        const auto refused = fx.callAction(id, "lib-read", {{"query", "queue-occurrences"}, {"limit", 1}});
        NT_VERIFY(!refused.contains("result"));
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(refused, "error"), "code"), "resource_limit");
        NT_VERIFY(outboxQuery(coreFile, updateListing, {SqlArg::blob(originalBody), ownedId}).isValid());
        restoreListing.dismiss();
    }
    const auto nativeOrder = [&] {
        std::vector<std::string> order;
        for (const auto &track : player.queue()) order.push_back(track.queueOccurrenceId);
        return order;
    };
    const auto storedOrder = [&] {
        std::vector<std::string> order;
        auto store = CoreStore::open(*corePathRes);
        if (store) {
            const auto current = store->currentQueue();
            if (current && *current) for (const auto &row : (*current)->occurrences)
                order.push_back(std::string(textMember(row.body, "id")));
        }
        return order;
    };
    {
        const auto before = nativeOrder();
        NT_COMPARE(storedOrder(), before);
        auto interrupted = enqueuePayload;
        interrupted["operation_id"] = "op-lost-publication";
        {
            const auto store = CoreStore::open(*corePathRes);
            NT_VERIFY(store);
            const auto initial = store->installation();
            NT_VERIFY(initial);
            interrupted["expected_revision"] = static_cast<std::int64_t>(initial->frontier);
        }
        WitnessFault fault(coreFile);
        NT_VERIFY(fault.block());
        const auto failed = fx.callAction(id, "lib-command", interrupted);
        const auto committed = storedOrder();
        NT_COMPARE(committed.size(), before.size() + 2);
        NT_COMPARE((std::vector<std::string>(committed.begin(), committed.begin() + static_cast<std::ptrdiff_t>(before.size()))), before);
        NT_COMPARE(nativeOrder(), committed);
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(failed, "error"), "code"), "storage_unavailable");
        NT_VERIFY(fault.restore());

        player.moveRows({static_cast<int>(committed.size() - 1)}, 0);
        player.removeRows({static_cast<int>(committed.size() - 1)});
        const auto edited = nativeOrder();
        NT_COMPARE(edited.front(), committed.back());
        NT_VERIFY(!vecContains(edited, committed.at(committed.size() - 2)));

        // Replay while the timer still owes the native remove and reorder.
        const auto exact = nj::getObjectOrEmpty(fx.callAction(id, "lib-command", interrupted), "result");
        NT_VERIFY(nj::getBool(exact, "replayed"));
        NT_COMPARE(nj::getArrayOrEmpty(exact, "occurrences"),
            (nj::Json::array({committed.at(committed.size() - 2), committed.back()})));
        NT_COMPARE(nativeOrder(), edited);
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        NT_TRY_VERIFY(saved->has_value());
        NT_VERIFY(**saved);
        NT_COMPARE(storedOrder(), edited);

        const auto installed = CoreStore::open(*corePathRes);
        NT_VERIFY(installed);
        const auto liveRevision = installed->installation();
        NT_VERIFY(liveRevision);
        const auto rejected = fx.callAction(id, "lib-command", {
            {"operation_id", "op-definitive-rejection"}, {"command", "enqueue"},
            {"expected_revision", static_cast<std::int64_t>(liveRevision->frontier)},
            {"args", nj::Json{{"items", nj::Json::array({nj::Json{{"item", "foreign"},
                {"listing", foreignListing}, {"title", "Foreign"}}})}}},
        });
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(rejected, "error"), "code"), "scope_denied");
        NT_COMPARE(nativeOrder(), edited);
        NT_COMPARE(storedOrder(), edited);
    }

    // Interleave a native edit between the extension commit and its live projection.
    // Only an append keeps the queue that admitted the two committed rows.
    for (const bool replace : {true, false}) {
        const auto before = nativeOrder();
        const auto admittedId = session.queueId();
        NT_VERIFY(!admittedId.empty());
        const auto native = makeExtTrack(id, replace ? "native-replacement" : "native-append");
        fx.host->setQueueBridge({
            .currentQueue = [&] { return player.queue(); },
            .beginEnqueue = [&, replace, native](bool next) {
                auto project = session.beginExtensionEnqueue(next);
                return [&, replace, native, project = std::move(project)](const CoreCommandOutcome *outcome) {
                    NT_VERIFY(outcome);
                    NT_COMPARE(outcome->committedQueueKey, session.queueId());
                    NT_COMPARE(outcome->committedQueueAppend.size(), std::size_t{2});
                    if (replace) {
                        session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
                        player.resetQueue({native}, 0);
                    } else {
                        session.markQueueAsSpontaneous();
                        player.appendTracks({native});
                    }
                    const auto nativeId = session.queueId();
                    project(outcome);
                    NT_COMPARE(session.queueId(), nativeId);
                };
            },
        });
        auto outgoing = enqueuePayload;
        outgoing["operation_id"] = replace ? "op-replaced-during-publication" : "op-appended-during-publication";
        const auto current = CoreStore::open(*corePathRes);
        NT_VERIFY(current);
        const auto installation = current->installation();
        NT_VERIFY(installation);
        outgoing["expected_revision"] = static_cast<std::int64_t>(installation->frontier);
        const auto reply = fx.callAction(id, "lib-command", outgoing);
        NT_VERIFY2(reply.contains("result"), nj::dumpJson(reply).c_str());
        if (replace) {
            NT_VERIFY(!session.queueId().empty());
            NT_VERIFY(session.queueId() != admittedId);
            NT_COMPARE(player.queue().size(), std::size_t(1));
            NT_COMPARE(player.queue().front().path, native.path);
        } else {
            NT_COMPARE(session.queueId(), admittedId);
            const auto ids = nj::getArrayOrEmpty(nj::getObjectOrEmpty(reply, "result"), "occurrences");
            NT_COMPARE(ids.size(), 2);
            NT_COMPARE(player.queue().size(), static_cast<std::size_t>(before.size() + 3));
            const auto &appended = player.queue().at(before.size());
            NT_COMPARE(appended.path, native.path);
            auto expectedOrder = before;
            expectedOrder.push_back(appended.queueOccurrenceId);
            expectedOrder.push_back(nj::getStringOr(ids.at(0)));
            expectedOrder.push_back(nj::getStringOr(ids.at(1)));
            NT_COMPARE(nativeOrder(), expectedOrder);
        }
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        NT_TRY_VERIFY(saved->value_or(false));
        NT_COMPARE(storedOrder(), nativeOrder());
    }

    bool closed = false;
    coordinator.close([&] { closed = true; });
    NT_VERIFY(nt::waitFor([&] { return closed; }, 5000));
    const auto refused = fx.callAction(id, "lib-command", proposePayload);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(refused, "error"), "code"), "storage_unavailable");
}

void ExtensionLeasesReportingTest::libraryReadRetiresQueuedAndRunningWork()
{
    const std::string id = "example.cancel-read";
    HostFixture fx;
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.start());
    auto profile = AppPaths::Profile{};
    profile.root = canonicalOrString(fx.rootPath());
    profile.data = fx.filePath("core-data");
    profile.state = fx.filePath("core-state");
    profile.cache = fx.filePath("core-cache");
    profile.config = fx.filePath("core-config");
    for (const auto &dir : {profile.data, profile.state, profile.cache, profile.config}) {
        const std::string qdir = dir;
        { std::error_code mkEc_; fs::create_directories(qdir, mkEc_); NT_VERIFY(!mkEc_); }
        NT_VERIFY(::chmod(qdir.c_str(), 0700) == 0);
    }
    const auto path = HistoryPath::checked(profile, GenerationId::mint());
    NT_VERIFY(path);
    std::optional<CoreResult<void>> ready;
    DomainCoordinator owner(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
    NT_TRY_VERIFY(ready.has_value());
    NT_VERIFY(*ready);
    fx.host->bindCatalogueOwner(owner);
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "library.read"}));

    const nj::Json query{{"query", "queue-occurrences"}};
    const auto error = [](const nj::Json &reply) { return nj::getString(nj::getObjectOrEmpty(reply, "error"), "code"); };
    auto &pool = nj::ThreadPool::global();
    {
        auto blocker = std::make_shared<QueueReadBarrier>();
        const std::size_t workers = pool.workerCount();
        const auto release = nt::makeScopeGuard([&] {
            blocker->resume.release(static_cast<std::ptrdiff_t>(workers));
            pool.waitForIdle();
        });
        for (std::size_t i = 0; i < workers; ++i) {
            NT_VERIFY(pool.submitDetached([blocker] {
                blocker->entered.release();
                (void)blocker->resume.try_acquire_for(std::chrono::milliseconds(5000));
            }));
        }
        for (std::size_t i = 0; i < workers; ++i) {
            NT_VERIFY(blocker->entered.try_acquire_for(std::chrono::milliseconds(1000)));
        }
        auto canceled = query;
        canceled["_cancel"] = true;
        NT_COMPARE(error(fx.callAction(id, "lib-read", canceled)), "canceled");
        NT_COMPARE(error(fx.callAction(id, "lib-read", canceled)), "canceled");
    }
    NT_VERIFY(nj::hasField(fx.callAction(id, "lib-read", query), "result"));

    QueueReadBarrier gate;
    queueReadBarrier = &gate;
    const auto stopTrace = nt::makeScopeGuard([&] {
        gate.resume.release();
        pool.waitForIdle();
        queueReadBarrier = nullptr;
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(traceQueueRead));
    });
    NT_COMPARE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(traceQueueRead)), SQLITE_OK);
    const auto cancelRunning = [&](const std::string &marker) {
        nj::NativeTimer notify;
        bool hit = false;
        notify.onTimeout([&] {
            if (gate.entered.try_acquire()) {
                hit = touchFile((fs::path(fx.stateDir(id)) / marker).string());
                notify.stop();
            }
        });
        notify.start(1);
        gate.armed = true;
        auto canceled = query;
        canceled["_cancel_marker"] = marker;
        const auto reply = fx.callAction(id, "lib-read", canceled);
        notify.stop();
        return hit ? error(reply) : std::string("worker-did-not-enter");
    };
    NT_COMPARE(cancelRunning("cancel-active-read"), "canceled");
    NT_COMPARE(error(fx.callAction(id, "lib-read", query)), "extension_busy");
    gate.resume.release();
    NT_TRY_VERIFY(nj::hasField(fx.callAction(id, "lib-read", query), "result"));
    NT_COMPARE(cancelRunning("cancel-before-shutdown"), "canceled");
    bool clean = false;
    bool blockedAtRelease = false;
    nj::NativeTimer releaseTimer;
    releaseTimer.setSingleShot(true);
    releaseTimer.onTimeout([&] {
        blockedAtRelease = gate.blocked;
        gate.resume.release();
    });
    releaseTimer.start(1300);
    nj::ElapsedTimer shutdownTime;
    shutdownTime.start();
    NT_VERIFY(fx.close(std::chrono::milliseconds(1000), &clean));
    NT_VERIFY(!clean);
    NT_VERIFY(shutdownTime.elapsedMs() >= 1000);
    NT_VERIFY(blockedAtRelease);
    pool.waitForIdle();
}

void ExtensionLeasesReportingTest::redactionReservedCapabilitiesAndV1Compatibility()
{
    const std::string id = "example.redact";
    const std::string reservedReq = "example.reservedreq";
    const std::string reservedOpt = "example.reservedopt";
    const std::string undeclared = "example.undeclared";
    const std::string v1Only = "example.v1only";

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id));
    NT_VERIFY(fx.addE1b(reservedReq, {}, {"actions", "operations"}, {}));
    NT_VERIFY(fx.addE1b(reservedOpt, {}, {"actions", "media.resolve", "playback.report"}, {"operations", "ui.surface"}));
    NT_VERIFY(fx.addE1b(undeclared, "undeclared-grant", {"actions", "media.resolve", "playback.report"}, {}));
    NT_VERIFY(fx.addV1RequiredOnly(v1Only));
    NT_VERIFY(fx.start());

    // 1. Reserved capabilities: operations & ui.surface refused as required and NEVER advertised/granted as optional.
    NT_VERIFY(!fx.host->setEnabled(reservedReq, true));
    NT_COMPARE(fx.stateOf(reservedReq), std::optional{ExtensionStatus::State::Refused});
    NT_VERIFY(fx.host->setEnabled(reservedOpt, true));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->granted, "operations"));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->granted, "ui.surface"));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->availableOptional, "operations"));
    NT_VERIFY(!vecContains(fx.status(reservedOpt)->availableOptional, "ui.surface"));

    // 2. Negative control: helper echoing undeclared grant fails handshake.
    NT_VERIFY(fx.host->setEnabled(undeclared, true));
    const auto badHandshake = fx.callAction(undeclared, "lib-read", {});
    NT_VERIFY(badHandshake.contains("action_error"));

    // 3. Redaction: play secret URL and loopback-gateway URL; verify ZERO leakage in IPC, Track,
    //    QueueSession snapshot, outbox SQLite, and host.log.
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    MprisService mpris(/*registerImmediately=*/false);
    player.resetQueue({
        makeExtTrack(id, "track-secret-url", "Secret Track"),
        makeExtTrack(id, "track-gateway", "Gateway Track"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    mpris.setTrack(player.currentTrack());
    const std::string mprisMeta1 = nj::dumpJson(mpris.metadata());
    const std::string mprisJson1 = mpris.currentTrackJson();
    backend->advancePosition(20);
    player.next();
    NT_VERIFY(nt::waitFor([&] {
        return player.queueIndex() == 1 && backend->state() == PlaybackBackend::State::Playing;
    }, 5000));
    mpris.setTrack(player.currentTrack());
    const std::string mprisMeta2 = nj::dumpJson(mpris.metadata());
    const std::string mprisJson2 = mpris.currentTrackJson();
    backend->advancePosition(20);
    player.stop();
    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id).size() >= 4; }, 5000));

    const std::string ipcBytes = nj::dumpJson(fx.host->handleIpc("extensions-status", muzaiten::native::Json::object()));
    const std::string snapBytes = nj::dumpJson(QueueSession::snapshotTrackToJson(player.currentTrack(), true));
    const std::string logBytes = readRawFile((fs::path(fx.cacheDir(id)) / ("host.log")).string());
    const std::string outboxBytes = readRawFile(fx.paths.outboxPath) + readRawFile(fx.paths.outboxPath + "-wal");
    const auto events = fx.outboxEvents(id);
    for (const auto &event : events) {
        const auto correlation = nj::getString(event, "lease");
        NT_VERIFY(isValidCanonicalUuid(correlation));
    }

    const std::vector<std::string> forbidden{
        "lease-1",
        "lease-2",
        "SECRET_STREAM_TOKEN_777",
        "SECRET_GW_TOKEN_999",
        "cdn.example.invalid",
        "127.0.0.1:18080",
    };
    for (const auto &secret : forbidden) {
        NT_VERIFY2(ipcBytes.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(snapBytes.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisMeta1.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisJson1.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisMeta2.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(mprisJson2.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(logBytes.find(secret) == std::string::npos, secret.c_str());
        NT_VERIFY2(outboxBytes.find(secret) == std::string::npos, secret.c_str());
    }

    // 4. Required-only v1 helper compatibility: resolves, plays, and reports without lease/connections grants.
    NT_VERIFY(fx.host->setEnabled(v1Only, true));
    player.resetQueue({makeExtTrack(v1Only, "fixture", "Legacy V1")});
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->advancePosition(20);
    NT_VERIFY(!player.activeSource().lease.valid());
    player.stop();
    NT_VERIFY(nt::waitFor([&] { return fx.status(v1Only)->outboxBacklog == 0 && !fx.outboxEvents(v1Only).empty(); }, 5000));
}

void ExtensionLeasesReportingTest::listenTrackerUpdateDurationShortensThreshold()
{
    ListenTracker tracker;
    nt::SignalSpy reached(tracker.listenReached);
    Track extTrack;
    extTrack.path = "muzaiten-ext://org.muzaiten.ytm/item/abc123";
    extTrack.title = "Unknown Upfront Duration";
    extTrack.artistName = "Artist";
    extTrack.durationMs = 0; // Missing upfront duration defaults to 240s threshold.
    tracker.resumeTrack(extTrack, 75000, true);
    NT_COMPARE(reached.count(), 0);
    // Real duration arrives from GStreamer (140s -> 70s threshold); 75s elapsed now qualifies.
    tracker.updateDuration(140000);
    NT_COMPARE(reached.count(), 1);
    const auto emitted = reached.arg<0>(0);
    NT_COMPARE(emitted.durationMs, std::int64_t{140000});
    // Subsequent duration jitter must not duplicate the listen.
    tracker.updateDuration(142000);
    NT_COMPARE(reached.count(), 1);
}

// Runs slightly over 1 s (~1.1 s) because it exercises five offline Python helper
// launches (direct ExtensionProcess, raw JSONL deadline expiry, and three full
// ExtensionHost cold-start cycles across SessionMemory and Keyring backends).
void ExtensionLeasesReportingTest::coldStartScopedWaitsForSecrets()
{
    const std::string secretsExe = secretsFixturePath();
    NT_VERIFY2(isExecutableFile(secretsExe), secretsExe.c_str());

    // Part A: Extension-owned readiness in the offline secrets fixture (ExtensionProcess direct):
    // holds incoming connection-scoped requests while post-open secrets.get is in flight,
    // honours cancel and deadline_ms, flushes on success, and never dispatches canceled or
    // expired held requests after secrets.get completes.
    {
        nt::TempDir procDir;
        NT_VERIFY(procDir.isValid());
        const std::string statePath = (procDir.path() / "state").string();
        const std::string traceFile = (fs::path(statePath) / ("trace.jsonl")).string();
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = muzaiten::native::Json::array({1});
        manifest.status.id = "example.secretsdirect";
        manifest.status.version = "1.0";
        manifest.status.executable = secretsExe;
        manifest.arguments = {manifest.status.id, manifest.status.version,
                              "--bootstrap-slot", "credential", "--trace", "trace.jsonl"};
        manifest.status.capabilities = {"connections", "actions", "media.resolve"};
        manifest.status.availableOptional = {"secrets"};
        manifest.status.granted = {"connections", "actions", "media.resolve", "secrets"};
        manifest.secretSlots = {"credential"};

        ExtensionProcess process(manifest, (procDir.path() / "data").string(),
                                 statePath, (procDir.path() / "cache").string());
        const nj::Json boundRef{{"connection", "00112233445566778899aabbccddeeff"}, {"generation", 1}};
        ExtensionProcess::IncomingReply heldSecretReply;
        bool openReplied = false;
        process.requested = [&](std::string method, muzaiten::native::Json, std::shared_ptr<ExtensionProcess::Incoming>,
                                ExtensionProcess::IncomingReply reply) {
            if (method == "connections.open") {
                openReplied = true;
                reply((boundRef), {});
            } else if (method == "secrets.get") {
                heldSecretReply = std::move(reply);
            } else {
                reply(muzaiten::native::Json::object(), "unknown_method");
            }
        };
        NT_VERIFY(process.start());
        NT_VERIFY(nt::waitFor([&] { return openReplied && static_cast<bool>(heldSecretReply); }, 5000));

        // While post-open secrets.get is held, send three connection-scoped requests:
        // 1) canceled via cancel message, 2) expires on its own deadline_ms, 3) succeeds once secrets.get replies.
        std::optional<Async::Result<muzaiten::native::Json>> canceledReply, expiredReply, okReply;
        nj::Json cancelActionParams = boundRef;
        cancelActionParams["action"] = "fixture";
        cancelActionParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                                         {"tag", "canceled-req"}};

        nj::Json okActionParams = boundRef;
        okActionParams["action"] = "fixture";
        okActionParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                                     {"tag", "ok-req"}};

        nj::Json mediaParams = boundRef;
        mediaParams["item"] = "track-exp";
        mediaParams["purpose"] = "play";

        process.request(101, "actions.invoke", (cancelActionParams), 4000, [&](auto r) { canceledReply = std::move(r); });
        process.request(102, "media.resolve", (mediaParams), 120, [&](auto r) { expiredReply = std::move(r); });
        process.request(103, "actions.invoke", (okActionParams), 4000, [&](auto r) { okReply = std::move(r); });

        // Confirm all three requests entered the fixture's hold queue before canceling.
        NT_VERIFY(nt::waitFor([&] {
            int heldCount = 0;
            for (const auto &ev : readJsonl(traceFile)) {
                if (nj::getString(ev, "event") == "held") ++heldCount;
            }
            return heldCount == 3;
        }, 5000));

        process.cancel(101);
        NT_VERIFY(nt::waitFor([&] { return canceledReply.has_value(); }, 5000));
        NT_COMPARE(canceledReply->status, Async::Status::Canceled);
        NT_COMPARE(canceledReply->error.code, std::string("canceled"));

        NT_VERIFY(nt::waitFor([&] { return expiredReply.has_value(); }, 5000));
        NT_COMPARE(expiredReply->status, Async::Status::Failed);
        NT_COMPARE(expiredReply->error.code, "timeout");
        NT_VERIFY(!okReply.has_value());

        // Deliver the loaded credential; only the surviving held request may be dispatched.
        nj::Json secretResult = boundRef;
        secretResult["value"] = std::string("\xef\xbb\xbf synthetic-credential-fixture-first") + '\0' + " \xf0\x9f\x99\x82 ";
        heldSecretReply((secretResult), {});
        NT_VERIFY(nt::waitFor([&] { return okReply.has_value(); }, 5000));
        NT_VERIFY2(okReply->ok(), okReply->error.code.c_str());
        NT_COMPARE(nj::getString(*okReply->value, "text"), "loaded");

        process.stop();
        NT_VERIFY(nt::waitFor([&] { return !process.running(); }, 5000));

        // Assert from fixture trace that neither the canceled action nor the expired resolve was
        // dispatched after secrets.get replied, and only ok-req ran.
        const auto traceEvents = readJsonl(traceFile);
        bool sawHeldCancel = false;
        int mediaDispatches = 0;
        std::vector<std::string> dispatchedActionTags;
        for (const auto &ev : traceEvents) {
            const std::string kind = nj::getString(ev, "event");
            if (kind == "held_canceled" && nj::getString(ev, "tag") == "canceled-req")
                sawHeldCancel = true;
            else if (kind == "media.resolve")
                ++mediaDispatches;
            else if (kind == "actions.invoke")
                dispatchedActionTags.push_back(nj::getString(ev, "tag"));
        }
        NT_VERIFY(sawHeldCancel);
        NT_COMPARE(mediaDispatches, 0);
        NT_COMPARE(dispatchedActionTags, std::vector<std::string>{"ok-req"});
    }

    // Part A2: Raw JSONL exchange with the fixture without sending any host cancel on the timed-out
    // request, proving the fixture enforces deadline_ms itself and drops both canceled and expired
    // held requests rather than executing them after secrets.get replies.
    {
        nt::TempDir rawDir;
        NT_VERIFY(rawDir.isValid());
        const std::string statePath = (rawDir.path() / "state").string();
        const std::string dataPath = (rawDir.path() / "data").string();
        const std::string traceFile = (fs::path(statePath) / ("direct-trace.jsonl")).string();
        std::error_code mkEc;
        fs::create_directories(statePath, mkEc);
        NT_VERIFY(!mkEc);
        fs::create_directories(dataPath, mkEc);
        NT_VERIFY(!mkEc);

        nt::AsyncProcess proc;
        NT_VERIFY(proc.start(secretsExe,
            {"example.secretsraw", "1.0", "--bootstrap-slot", "credential", "--trace", "direct-trace.jsonl"},
            {{"MUZAITEN_EXTENSION_STATE_DIR", statePath}, {"MUZAITEN_EXTENSION_DATA_DIR", dataPath}}));
        NT_VERIFY(proc.waitForStarted(5000));

        std::string stdoutBuf;
        std::vector<nj::Json> messages;
        auto pumpStdout = [&] {
            stdoutBuf += proc.readAllStandardOutput();
            std::size_t nl = std::string::npos;
            while ((nl = stdoutBuf.find('\n')) != std::string::npos) {
                const std::string line = trimAscii(std::string_view(stdoutBuf).substr(0, nl));
                stdoutBuf.erase(0, nl + 1);
                if (!line.empty()) messages.push_back(nj::parseJsonObject(line).value_or(nj::Json::object()));
            }
        };
        proc.onReadyReadStdout(pumpStdout);
        auto sendJson = [&](const nj::Json &obj) {
            const std::string line = nj::dumpJson(obj) + '\n';
            NT_VERIFY(proc.write(line));
        };
        auto findMsg = [&](auto pred) -> std::optional<nj::Json> {
            for (const auto &m : messages) {
                if (pred(m)) return m;
            }
            return std::nullopt;
        };

        sendJson({{"v", 1}, {"type", "hello"}, {"protocol_versions", nj::Json::array({1})},
                  {"host", nj::Json{{"name", "muzaiten"}, {"version", "test"}}},
                  {"granted", nj::Json::array({"connections", "actions", "media.resolve", "secrets"})}});
        std::optional<nj::Json> openReq;
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            openReq = findMsg([](const nj::Json &m) {
                return nj::getValue(m, "type") == "request" && nj::getValue(m, "method") == "connections.open";
            });
            return openReq.has_value();
        }, 5000));

        const nj::Json boundRef{{"connection", "00112233445566778899aabbccddeeff"}, {"generation", 1}};
        sendJson({{"v", 1}, {"type", "reply"}, {"id", nj::getValue(*openReq, "id")}, {"result", boundRef}});
        std::optional<nj::Json> secretReq;
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            secretReq = findMsg([](const nj::Json &m) {
                return nj::getValue(m, "type") == "request" && nj::getValue(m, "method") == "secrets.get";
            });
            return secretReq.has_value();
        }, 5000));

        // Send three held requests; cancel id=1, let id=2 expire on deadline_ms with NO host cancel.
        nj::Json cancelParams = boundRef;
        cancelParams["action"] = "fixture";
        cancelParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                                   {"tag", "direct-cancel"}};
        nj::Json expParams = boundRef;
        expParams["item"] = "direct-exp";
        expParams["purpose"] = "play";
        nj::Json okParams = boundRef;
        okParams["action"] = "fixture";
        okParams["input"] = nj::Json{{"op", "use-secret"}, {"expect", "first"},
                                               {"tag", "direct-ok"}};
        sendJson({{"v", 1}, {"type", "request"}, {"id", 1},
                  {"method", "actions.invoke"}, {"params", cancelParams}, {"deadline_ms", 4000}});
        sendJson({{"v", 1}, {"type", "request"}, {"id", 2},
                  {"method", "media.resolve"}, {"params", expParams}, {"deadline_ms", 80}});
        sendJson({{"v", 1}, {"type", "request"}, {"id", 3},
                  {"method", "actions.invoke"}, {"params", okParams}, {"deadline_ms", 4000}});

        NT_VERIFY(nt::waitFor([&] {
            int heldCount = 0;
            for (const auto &ev : readJsonl(traceFile)) {
                if (nj::getString(ev, "event") == "held") ++heldCount;
            }
            return heldCount == 3;
        }, 5000));

        sendJson({{"v", 1}, {"type", "cancel"}, {"id", 1}});
        std::optional<nj::Json> r1, r2, r3;
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            r1 = findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 1; });
            r2 = findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 2; });
            return r1.has_value() && r2.has_value();
        }, 5000));
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(*r1, "error"), "code"), "canceled");
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(*r2, "error"), "code"), "timeout");
        NT_VERIFY(!findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 3; }).has_value());

        nj::Json secretResult = boundRef;
        secretResult["value"] = std::string("\xef\xbb\xbf synthetic-credential-fixture-first") + '\0' + " \xf0\x9f\x99\x82 ";
        sendJson({{"v", 1}, {"type", "reply"}, {"id", nj::getValue(*secretReq, "id")}, {"result", secretResult}});
        NT_VERIFY(nt::waitFor([&] {
            pumpStdout();
            r3 = findMsg([](const nj::Json &m) { return nj::getValue(m, "type") == "reply" && nj::getValue(m, "id") == 3; });
            return r3.has_value();
        }, 5000));
        NT_COMPARE(nj::getString(nj::getObjectOrEmpty(*r3, "result"), "text"), "loaded");

        proc.closeWriteChannel();
        NT_VERIFY(proc.waitForFinished(5000));

        const auto directTrace = readJsonl(traceFile);
        bool sawCancel = false, sawTimeout = false;
        int mediaDispatches = 0;
        std::vector<std::string> dispatchedTags;
        for (const auto &ev : directTrace) {
            const std::string kind = nj::getString(ev, "event");
            if (kind == "held_canceled" && nj::getString(ev, "tag") == "direct-cancel") sawCancel = true;
            else if (kind == "held_timeout" && nj::getString(ev, "item") == "direct-exp") sawTimeout = true;
            else if (kind == "media.resolve") ++mediaDispatches;
            else if (kind == "actions.invoke") dispatchedTags.push_back(nj::getString(ev, "tag"));
        }
        NT_VERIFY(sawCancel);
        NT_VERIFY(sawTimeout);
        NT_COMPARE(mediaDispatches, 0);
        NT_COMPARE(dispatchedTags, std::vector<std::string>{"direct-ok"});
    }

    // Part B: End-to-end ExtensionHost with the real offline secrets fixture (which publishes NO status
    // notifications): host flushes queued media.resolve and actions.invoke immediately on connections.open
    // reply; the fixture holds both until post-open secrets.get finishes and fails them at once on error.
    {
        const std::string id = "example.coldsecrets";
        HostFixture fx;
        NT_VERIFY(fx.dir.isValid());

        nj::Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Cold Secrets Fixture"},
            {"version", "1.0"}, {"executable", secretsExe},
            {"args", nj::Json::array({id, "1.0", "--bootstrap-slot", "credential", "--trace", "trace.jsonl"})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "actions", "media.resolve"})},
            {"optional_capabilities", nj::Json::array({"secrets"})},
            {"secret_slots", nj::Json::array({"credential"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "fixture"}, {"label", "Fixture"},
                {"placement", "extensions-menu"}, {"input", "text"},
            }})},
        };
        NT_VERIFY(nt::writeFile((fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string(), nj::dumpJson(manifest)));

        const std::string idStd = id;
        NT_VERIFY(fx.start());
        NT_VERIFY(fx.host->selectSecretBackend(ExtensionSecretBackend::SessionMemory));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        NT_VERIFY(nj::getBool(
            fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

        // Launch 1: store a credential in SessionMemory so launch 2 loads it via post-open secrets.get.
        std::optional<Async::Result<ActionResult>> putReply;
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "put"}, {"expect", "first"}},
            [&](auto r) { putReply = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return putReply.has_value(); }, 5000));
        NT_VERIFY(putReply->ok());
        NT_COMPARE(putReply->value->message, std::string("ok"));

        // Stop cleanly while retaining saved connection and SessionMemory secret.
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        NT_VERIFY(!fx.activeConnection(id).has_value());

        // Launch 2: cold-start media.resolve AND actions.invoke both queue across connections.open,
        // flush without any status notification, are held by the fixture during secrets.get, and succeed.
        Track track = makeExtTrack(id, "track-cold", "Cold Track");
        std::optional<Async::Result<PlayableSource>> resolved;
        std::optional<Async::Result<ActionResult>> actionRes;
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        NT_VERIFY2(resolved->ok(), (resolved->error.code + ": " + resolved->error.message).c_str());
        NT_VERIFY2(actionRes->ok(), (actionRes->error.code + ": " + actionRes->error.message).c_str());
        NT_COMPARE(actionRes->value->message, std::string("loaded"));

        // Verify trace shows secrets.get succeeded before both requests ran, with zero status barrier.
        const auto lines = readJsonl((fs::path(fx.stateDir(id)) / ("trace.jsonl")).string());
        int openPos = -1, getPos = -1, resolvePos = -1, actionPos = -1;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const auto &obj = lines.at(i);
            if (nj::getInt(obj, "launch") != 2) continue;
            const std::string ev = nj::getString(obj, "event");
            if (ev == "connections.open") openPos = static_cast<int>(i);
            else if (ev == "secrets.get") { NT_VERIFY(nj::getBool(obj, "ok")); getPos = static_cast<int>(i); }
            else if (ev == "media.resolve") { NT_VERIFY(nj::getBool(obj, "secrets_loaded")); resolvePos = static_cast<int>(i); }
            else if (ev == "actions.invoke") { NT_VERIFY(nj::getBool(obj, "secrets_loaded")); actionPos = static_cast<int>(i); }
        }
        NT_VERIFY(openPos >= 0 && getPos > openPos && resolvePos > getPos && actionPos > getPos);

        // Launch 3: delete the saved secret, cold-start again -> held requests fail at once with needs_sign_in.
        std::optional<Async::Result<ActionResult>> delReply;
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "delete"}}, [&](auto r) { delReply = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return delReply.has_value(); }, 5000));
        NT_VERIFY(delReply->ok());

        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        resolved.reset();
        actionRes.reset();
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        NT_VERIFY(!resolved->ok());
        NT_COMPARE(resolved->error.code, std::string("needs_sign_in"));
        NT_VERIFY(!actionRes->ok());
        NT_COMPARE(actionRes->error.code, std::string("needs_sign_in"));

        // Launch 4: Keyring backend with no Secret Service on private D-Bus -> fails at once with storage_unavailable.
        NT_VERIFY(fx.host->selectSecretBackend(ExtensionSecretBackend::Keyring));
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        resolved.reset();
        actionRes.reset();
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        NT_VERIFY(!resolved->ok());
        NT_COMPARE(resolved->error.code, std::string("storage_unavailable"));
        NT_VERIFY(!actionRes->ok());
        NT_COMPARE(actionRes->error.code, std::string("storage_unavailable"));
        NT_VERIFY(fx.close());
    }

    // Part C: Every connection-scoped method (including actions.invoke) queues during cold start when a saved
    // connection exists, and flushes on connections.open reply without any status notification or secrets grant.
    {
        const std::string id = "example.scopedall";
        HostFixture fx;
        NT_VERIFY(fx.dir.isValid());

        nt::TestTcpServer gate;
        NT_VERIFY(gate.listen(0));
        std::unique_ptr<nt::TestSocket> client;
        gate.onNewConnection([&] {
            client = gate.nextPendingConnection();
        });

        const std::string exe = fx.filePath("bin/scoped_all.py");
        const std::string script = R"PY(#!/usr/bin/env python3
import json, os, socket, sys, wave
from pathlib import Path

port = int(sys.argv[1])
state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

log_path = state_dir / "requests.jsonl"
launch_path = state_dir / "launch"
launch = int(launch_path.read_text().strip()) + 1 if launch_path.exists() else 1
launch_path.write_text(str(launch))

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

binding = {}
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.scopedall", "version": "1.0"},
              "capabilities": msg["granted"]})
        if launch >= 2:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            sock.makefile("r").readline()
            sock.close()
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Synthetic"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
    elif t == "request":
        method = msg["method"]
        params = msg.get("params", {})
        with log_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"launch": launch, "method": method, "bound": bool(binding),
                                 "has_scope": ("connection" in params and "generation" in params)}) + "\n")
        if method == "actions.invoke":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "kind": "message", "text": "ok"}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        elif method == "playlists.list":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "playlists": [], "next": None}})
        elif method == "playlists.read":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "playlist_id": "pl-1", "title": "PL", "revision": "r1",
                             "editable": True, "items": [], "next": None}})
        elif method == "playlists.apply_diff":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "playlist_id": "pl-1", "revision": "r2"}})
        elif method == "track.feedback":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "item": "t1", "feedback": "like"}})
        elif method in ("radio.start", "radio.next", "radio.tune"):
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "session_id": "s1", "title": "R", "tracks": []}})
        elif method == "accounts.list":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "accounts": [{"id": "a1", "label": "Primary", "active": True}]}})
        elif method == "accounts.switch":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "account_label": "Primary"}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY";
        NT_VERIFY(nt::writeFile(exe, script));
        NT_VERIFY(::chmod(exe.c_str(), 0700) == 0);

        nj::Json manifest{
            {"manifest_version", 1}, {"id", id}, {"name", "Scoped All Fixture"},
            {"version", "1.0"}, {"executable", exe},
            {"args", nj::Json::array({std::to_string(gate.serverPort())})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "actions", "media.resolve", "playlists.write", "radio"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "ping"}, {"label", "Ping"},
                {"placement", "extensions-menu"}, {"input", "none"},
            }})},
        };
        NT_VERIFY(nt::writeFile((fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string(), nj::dumpJson(manifest)));

        const std::string idStd = id;
        NT_VERIFY(fx.start());
        NT_VERIFY(fx.host->setEnabled(idStd, true));
        NT_VERIFY(nj::getBool(
            fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

        // Stop cleanly while keeping saved connection; on launch 2, helper pauses before connections.open.
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true));
        NT_VERIFY(!fx.activeConnection(id).has_value());

        int okCount = 0;
        int doneCount = 0;
        auto finish = [&](bool ok) { ++doneCount; if (ok) ++okCount; };

        fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { finish(r.ok()); });
        fx.host->resolver().resolve(makeExtTrack(id, "t1", "T1"), ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { finish(r.ok()); });
        fx.host->listExtensionPlaylists(idStd, {}, [&](auto r) { finish(r.ok()); });
        fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { finish(r.ok()); });
        fx.host->applyExtensionPlaylistDiff(idStd, "pl-1", "r1", {}, [&](auto r) { finish(r.ok()); });
        fx.host->sendTrackFeedback(idStd, "t1", "like", [&](auto r) { finish(r.ok()); });
        ExtensionRadioSeed seed;
        seed.kind = "item";
        seed.id = "t1";
        fx.host->startExtensionRadio(idStd, seed, {}, [&](auto r) { finish(r.ok()); });
        const std::string pin = fx.host->serviceRouting()->extension(idStd)->activeConnectionId;
        fx.host->nextExtensionRadio(idStd, "s1", "c1", [&](auto r) { finish(r.ok()); }, pin);
        fx.host->tuneExtensionRadio(idStd, "s1", "chill", [&](auto r) { finish(r.ok()); }, pin);
        fx.host->listAccounts(idStd, [&](auto r) { finish(r.ok()); });
        fx.host->switchAccount(idStd, "a1", "Primary", {}, [&](auto r) { finish(r.ok()); });

        // Helper has completed hello and paused before connections.open; ZERO requests may have arrived yet.
        NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
        NT_COMPARE(doneCount, 0);
        NT_VERIFY(readJsonl((fs::path(fx.stateDir(id)) / ("requests.jsonl")).string()).empty());

        // Release connections.open; all 11 connection-scoped methods flush with connection + generation.
        client->write("open\n");
        client->flush();
        NT_VERIFY(nt::waitFor([&] { return doneCount == 11; }, 5000));
        NT_COMPARE(okCount, 11);

        const auto seen = readJsonl((fs::path(fx.stateDir(id)) / ("requests.jsonl")).string());
        NT_COMPARE(seen.size(), 11);
        for (const auto &row : seen) {
            NT_VERIFY2(nj::getBool(row, "bound"), (nj::getString(row, "method")).c_str());
            NT_VERIFY2(nj::getBool(row, "has_scope"), (nj::getString(row, "method")).c_str());
        }
        NT_VERIFY(fx.close());
    }
}

void ExtensionLeasesReportingTest::coldStartQueuedRequestsKeepDeadlines()
{
    const std::string id = "example.colddeadlines";

    nt::TestTcpServer gate;
    NT_VERIFY(gate.listen(0));
    std::unique_ptr<nt::TestSocket> client;
    int gateConnections = 0;
    gate.onNewConnection([&] {
        client = gate.nextPendingConnection();
        ++gateConnections;
    });

    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    std::int64_t fakeNowMs = 1'000'000;
    fx.timing.maintenanceMs = 10;
    fx.timing.monotonicClock = [&] { return fakeNowMs; };

    const std::string exe = fx.filePath("bin/cold_deadlines.py");
    const std::string script = R"PY(#!/usr/bin/env python3
import json, os, socket, sys, wave
from pathlib import Path

port = int(sys.argv[1])
version = sys.argv[2] if len(sys.argv) > 2 else "1.0"
state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

dl_path = state_dir / "deadlines.jsonl"
launch_path = state_dir / "launch"
launch = int(launch_path.read_text().strip()) + 1 if launch_path.exists() else 1
launch_path.write_text(str(launch))

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

seq = 0
pending = {}
binding = {}
def req(method, params, cb):
    global seq
    seq += 1
    pending[seq] = cb
    emit({"type": "request", "id": seq, "method": method, "params": params, "deadline_ms": 4000})

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.colddeadlines", "version": version},
              "capabilities": msg["granted"]})
        cmd = "open"
        if launch >= 2:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            cmd = sock.makefile("r").readline().strip()
            sock.close()
        if cmd == "exit":
            sys.exit(0)
        def on_open(reply):
            global binding
            if "result" in reply:
                binding = reply["result"]
        if cmd == "open-wrong":
            req("connections.open", {"account": "acct-other", "name": "Other"}, on_open)
        elif cmd == "open-invalid":
            req("connections.open", {"account": "", "name": "Broken"}, on_open)
        else:
            req("connections.open", {"account": "acct-1", "name": "Synthetic"}, on_open)
    elif t == "reply":
        cb = pending.pop(msg.get("id"), None)
        if cb: cb(msg)
    elif t == "request":
        method = msg.get("method", "")
        with dl_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"launch": launch, "method": method, "deadline_ms": msg.get("deadline_ms", 0)}) + "\n")
        if method == "playlists.read":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "playlist_id": "pl-1", "title": "PL", "revision": "r1",
                             "editable": True, "items": [], "next": None}})
        elif method == "accounts.list":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "accounts": [{"id": "primary", "label": "Primary", "active": True}]}})
        elif method == "actions.invoke":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "kind": "message", "text": "ok"}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY";
    NT_VERIFY(nt::writeFile(exe, script));
    NT_VERIFY(::chmod(exe.c_str(), 0700) == 0);

    nj::Json manifest{
        {"manifest_version", 1}, {"id", id}, {"name", "Cold Deadlines Fixture"},
        {"version", "1.0"}, {"executable", exe},
        {"args", nj::Json::array({std::to_string(gate.serverPort()), "1.0"})},
        {"protocol_versions", nj::Json::array({1})},
        {"capabilities", nj::Json::array({"connections", "actions", "media.resolve", "playlists.write"})},
        {"optional_capabilities", nj::Json::array({"radio"})},
        {"actions", nj::Json::array({nj::Json{
            {"id", "ping"}, {"label", "Ping"},
            {"placement", "extensions-menu"}, {"input", "none"},
        }})},
    };
    const std::string manifestPath = (fs::path(fx.paths.manifestDirs.front()) / (id + ".extension.json")).string();
    auto writeManifest = [&](const nj::Json &obj) {
        NT_VERIFY(nt::writeFile(manifestPath, nj::dumpJson(obj)));
    };
    writeManifest(manifest);

    const std::string idStd = id;
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.host->setEnabled(idStd, true));
    NT_VERIFY(nj::getBool(
        fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
    NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

    auto resetColdStart = [&] {
        client = nullptr;
        NT_VERIFY(fx.host->setEnabled(idStd, false));
        NT_VERIFY(fx.host->setEnabled(idStd, true, false, {}));
        NT_VERIFY(!fx.activeConnection(id).has_value());
    };

    // Part A: Controlled-clock deadline accounting + expiry while still queued.
    // 1) Queue media.resolve (8s deadline) at t=1_000_000.
    // 2) Advance clock by 4s and queue playlists.read (30s), accounts.list (15s), actions.invoke (30s).
    // 3) Advance clock another 4.5s (total 8.5s for media.resolve, 4.5s for the rest):
    //    - media.resolve MUST expire while still queued with "timeout" and NEVER be dispatched.
    //    - Remaining three MUST dispatch with time spent queued deducted (neither clamped to 8s
    //      nor restarted to full 30s/15s budgets).
    resetColdStart();
    std::optional<Async::Result<PlayableSource>> mediaReply;
    std::optional<Async::Result<ExtensionPlaylistDetail>> plReply;
    std::optional<Async::Result<std::vector<ExtensionAccountEntry>>> acctReply;
    std::optional<Async::Result<ActionResult>> actReply;

    fx.host->resolver().resolve(makeExtTrack(id, "t-exp", "Exp"), ResolvePurpose::Play, QualityPolicy{},
        [&](auto r) { mediaReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));

    fakeNowMs += 4000;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->listAccounts(idStd, [&](auto r) { acctReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });

    fakeNowMs += 4500;
    NT_VERIFY(nt::waitFor([&] { return mediaReply.has_value(); }, 5000));
    NT_VERIFY(!mediaReply->ok());
    NT_COMPARE(mediaReply->error.code, std::string("timeout"));
    NT_VERIFY(!plReply.has_value() && !acctReply.has_value() && !actReply.has_value());

    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && acctReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY2(plReply->ok(), plReply->error.code.c_str());
    NT_VERIFY2(acctReply->ok(), acctReply->error.code.c_str());
    NT_VERIFY2(actReply->ok(), actReply->error.code.c_str());

    std::unordered_map<std::string, std::int64_t> observed;
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        if (nj::getInt(obj, "launch") != 2) continue;
        observed.emplace(nj::getString(obj, "method"), nj::getInt64(obj, "deadline_ms"));
    }
    NT_VERIFY(!observed.contains("media.resolve"));
    const std::int64_t plDl = observed.at("playlists.read");
    const std::int64_t acctDl = observed.at("accounts.list");
    const std::int64_t actDl = observed.at("actions.invoke");
    NT_VERIFY2(plDl > 20000 && plDl <= 26000, ("playlists.read deadline_ms=" + std::to_string(plDl)).c_str());
    NT_VERIFY2(acctDl > 8500 && acctDl <= 11000, ("accounts.list deadline_ms=" + std::to_string(acctDl)).c_str());
    NT_VERIFY2(actDl > 20000 && actDl <= 26000, ("actions.invoke deadline_ms=" + std::to_string(actDl)).c_str());

    // Part B: Failed connections.open (reopen account mismatch -> stale_connection) fails every queued request
    // immediately with stale_connection rather than timeout.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    client->write("open-wrong\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("stale_connection"));
    NT_COMPARE(actReply->error.code, std::string("stale_connection"));

    // Part C: Synchronously rejected connections.open (invalid params -> invalid_connection) fails every queued
    // request immediately with invalid_connection rather than timeout.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    client->write("open-invalid\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("invalid_connection"));
    NT_COMPARE(actReply->error.code, std::string("invalid_connection"));

    // Part D (preservation witness): Process exit before connections.open fails every queued request
    // immediately with extension_unavailable.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    client->write("exit\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("extension_unavailable"));
    NT_COMPARE(actReply->error.code, std::string("extension_unavailable"));

    // Part F: Process replacement via capability reapproval (setEnabled(id, true, false, optionalGrants))
    // while requests are queued before connections.open fails every queued request immediately with
    // extension_unavailable rather than stranding them after generation increments.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));
    const int preReapproveLaunch = std::atoi(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / ("launch")).string())).c_str());
    NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("extension_unavailable"));
    NT_COMPARE(actReply->error.code, std::string("extension_unavailable"));
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        NT_VERIFY(nj::getInt(obj, "launch") != preReapproveLaunch);
    }

    // Subsequent cold-start request after reapproval succeeds cleanly.
    const int beforeReapproveOpen = gateConnections;
    plReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeReapproveOpen && client != nullptr; }, 5000));
    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value(); }, 5000));
    NT_VERIFY2(plReply->ok(), plReply->error.code.c_str());

    // Part G: Sibling process replacement via approveUpdate (with session migration) while requests
    // are queued before connections.open fails every queued request immediately with extension_unavailable.
    client = nullptr;
    NT_VERIFY(fx.host->setEnabled(idStd, false));
    NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    NT_VERIFY(!fx.activeConnection(id).has_value());
    plReply.reset();
    actReply.reset();
    const int beforeUpdateGate = gateConnections;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeUpdateGate && client != nullptr; }, 5000));
    const int preUpdateLaunch = std::atoi(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / ("launch")).string())).c_str());

    nj::Json updatedManifest = manifest;
    updatedManifest["version"] = "1.1";
    updatedManifest["args"] = nj::Json::array({std::to_string(gate.serverPort()), "1.1"});
    writeManifest(updatedManifest);

    std::optional<bool> updateOk;
    std::string updateErr;
    const int beforeMigratedStart = gateConnections;
    fx.host->approveUpdate(idStd, {"radio"}, [&](bool ok, std::string err) {
        updateOk = ok;
        updateErr = std::move(err);
    });
    NT_VERIFY(nt::waitFor([&] { return updateOk.has_value() && plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY2(*updateOk, updateErr.c_str());
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("extension_unavailable"));
    NT_COMPARE(actReply->error.code, std::string("extension_unavailable"));
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        NT_VERIFY(nj::getInt(obj, "launch") != preUpdateLaunch);
    }
    // Let the migrated launch open so the saved connection is ready for Part H.
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeMigratedStart && client != nullptr; }, 5000));
    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

    // Part H: Removing the saved connection while requests are queued before connections.open fails
    // every queued request immediately with stale_connection and never dispatches them.
    client = nullptr;
    NT_VERIFY(fx.host->setEnabled(idStd, false));
    NT_VERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    NT_VERIFY(!fx.activeConnection(id).has_value());
    std::optional<ExtensionConnectionRef> savedRef;
    for (const auto &c : fx.status(id)->connections) {
        if (!c.retired) { savedRef = c.ref; break; }
    }
    NT_VERIFY(savedRef.has_value());

    plReply.reset();
    actReply.reset();
    const int beforeRemoveGate = gateConnections;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return gateConnections > beforeRemoveGate && client != nullptr; }, 5000));
    const int preRemoveLaunch = std::atoi(trimAscii(readRawFile((fs::path(fx.stateDir(id)) / ("launch")).string())).c_str());

    const auto removeRes = (fx.host->handleIpc("extensions-remove-connection", muzaiten::native::Json{
        {"id", idStd},
        {"connection", savedRef->id},
        {"generation", static_cast<int64_t>(savedRef->generation)},
    }));
    NT_VERIFY2(nj::getBool(removeRes, "ok"), (nj::getString(removeRes, "error")).c_str());
    NT_VERIFY(nt::waitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    NT_VERIFY(!plReply->ok() && !actReply->ok());
    NT_COMPARE(plReply->error.code, std::string("stale_connection"));
    NT_COMPARE(actReply->error.code, std::string("stale_connection"));
    client->write("open\n");
    client->flush();
    NT_VERIFY(nt::waitFor([&] { return !fx.activeConnection(id).has_value(); }, 5000));
    for (const auto &obj : readJsonl((fs::path(fx.stateDir(id)) / ("deadlines.jsonl")).string())) {
        NT_VERIFY(nj::getInt(obj, "launch") != preRemoveLaunch);
    }

    NT_VERIFY(fx.close());

    // Part E: Request already expired when flushPendingScoped runs (before maintenance tick fires)
    // must fail with "timeout" without ever being dispatched to the helper.
    {
        HostFixture fxFlush;
        NT_VERIFY(fxFlush.dir.isValid());
        std::int64_t flushNowMs = 5'000'000;
        fxFlush.timing.maintenanceMs = 60000;
        fxFlush.timing.monotonicClock = [&] { return flushNowMs; };

        const std::string flushId = "example.coldflush";
        const std::string flushIdStd = flushId;
        const std::string flushExe = fxFlush.filePath("bin/cold_flush.py");
        std::string flushScript = script;
        { const std::string from = "example.colddeadlines", to = "example.coldflush"; for (std::size_t pos = 0; (pos = flushScript.find(from, pos)) != std::string::npos; pos += to.size()) flushScript.replace(pos, from.size(), to); }
        NT_VERIFY(nt::writeFile(flushExe, flushScript));
        NT_VERIFY(::chmod(flushExe.c_str(), 0700) == 0);

        nj::Json fman = manifest;
        fman["id"] = flushId;
        fman["executable"] = flushExe;
        NT_VERIFY(nt::writeFile((fs::path(fxFlush.paths.manifestDirs.front()) / (flushId + ".extension.json")).string(), nj::dumpJson(fman)));

        NT_VERIFY(fxFlush.start());
        NT_VERIFY(fxFlush.host->setEnabled(flushIdStd, true));
        NT_VERIFY(nj::getBool(
            fxFlush.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", flushIdStd}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return fxFlush.activeConnection(flushId).has_value(); }, 5000));

        client = nullptr;
        NT_VERIFY(fxFlush.host->setEnabled(flushIdStd, false));
        NT_VERIFY(fxFlush.host->setEnabled(flushIdStd, true));
        NT_VERIFY(!fxFlush.activeConnection(flushId).has_value());

        std::optional<Async::Result<PlayableSource>> staleMedia;
        std::optional<Async::Result<ActionResult>> liveAction;
        fxFlush.host->resolver().resolve(makeExtTrack(flushId, "t-stale", "Stale"), ResolvePurpose::Play,
            QualityPolicy{}, [&](auto r) { staleMedia = std::move(r); });
        NT_VERIFY(nt::waitFor([&] { return client != nullptr; }, 5000));

        flushNowMs += 9000; // Past media.resolve's 8s deadline, while maintenance timer is 60s away.
        fxFlush.host->invokeAction(flushIdStd, "ping", {}, [&](auto r) { liveAction = std::move(r); });
        NT_VERIFY(!staleMedia.has_value());
        client->write("open\n");
        client->flush();
        NT_VERIFY(nt::waitFor([&] { return staleMedia.has_value() && liveAction.has_value(); }, 5000));
        NT_VERIFY(!staleMedia->ok());
        NT_COMPARE(staleMedia->error.code, std::string("timeout"));
        NT_VERIFY2(liveAction->ok(), liveAction->error.code.c_str());

        std::unordered_map<std::string, std::int64_t> flushSeen;
        for (const auto &obj : readJsonl((fs::path(fxFlush.stateDir(flushId)) / ("deadlines.jsonl")).string())) {
            if (nj::getInt(obj, "launch") != 2) continue;
            flushSeen.emplace(nj::getString(obj, "method"), nj::getInt64(obj, "deadline_ms"));
        }
        NT_VERIFY(!flushSeen.contains("media.resolve"));
        NT_VERIFY(flushSeen.contains("actions.invoke"));
        NT_VERIFY(fxFlush.close());
    }
}

void ExtensionLeasesReportingTest::mediaResolveParsesProvisionalArtworkFlag()
{
    Track track = makeExtTrack("example.art", "fixture-song");
    track.queueOccurrenceId = "art-occurrence";
    const auto expiry = currentEpochMs() + 600000;
    const nj::Json handle{{"url", "http://127.0.0.1/stream"},
                             {"expires_at_ms", expiry}, {"report_context", nj::Json::object()}};
    nj::Json replyArtwork;
    ExtensionMediaHooks hooks;
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        done({1, 0, Async::Status::Ok, (nj::Json{{"handle", handle}, {"artwork", replyArtwork}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const auto resolveOnce = [&] {
        Async::Result<PlayableSource> result;
        resolver.resolve(track, ResolvePurpose::Play, QualityPolicy{}, [&](auto value) { result = std::move(value); });
        return result;
    };

    // 1. Provisional flag true propagates onto MediaArtworkRef.
    replyArtwork = nj::Json{{"ref", "art-hqdefault"}, {"provisional", true}};
    auto result = resolveOnce();
    NT_VERIFY(result.ok());
    NT_COMPARE(result.value->artwork.ref, std::string("art-hqdefault"));
    NT_COMPARE(result.value->artwork.provisional, true);

    // 2. Omitted provisional flag defaults to false.
    replyArtwork = nj::Json{{"ref", "art-real-lh3"}};
    result = resolveOnce();
    NT_VERIFY(result.ok());
    NT_COMPARE(result.value->artwork.ref, "art-real-lh3");
    NT_COMPARE(result.value->artwork.provisional, false);

    // 3. Explicit non-bool provisional value is rejected with invalid_media_handle.
    replyArtwork = nj::Json{{"ref", "art-bad-prov"}, {"provisional", "yes"}};
    result = resolveOnce();
    NT_VERIFY(!result.ok());
    NT_COMPARE(result.error.code, "invalid_media_handle");
}

// Claim: an armed gapless successor delivers a durable `started` event marked
// `prospective: true` with `gapless_from`, persists that marker in the outbox,
// omits `prospective` on non-prospective starts and `ended` events (including
// crash-recovered `ended`), and settles a disarmed successor with
// `ended(replaced)` at zero audible time.
void ExtensionLeasesReportingTest::prospectiveGaplessStartWireMarkerAndSettlement()
{
    const std::string id = "example.prospective";
    const nj::Json capacity{
        {"peak_live_leases", 3},
        {"concurrent_reads", 2},
        {"min_speculative_resolve_interval_ms", 0},
        {"max_prefetch_depth", 1},
    };
    HostFixture fx;
    NT_VERIFY(fx.dir.isValid());
    NT_VERIFY(fx.addE1b(id, {}, {"actions", "media.resolve", "playback.report"},
                      {"connections", "lease"}, "acct-1", capacity));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.enableAndConnect(id, {"connections", "lease"}));

    const std::string eventsPath = (fs::path(fx.stateDir(id)) / ("events.jsonl")).string();
    const auto deliveredData = [&]() -> std::vector<nj::Json> {
        std::vector<nj::Json> out;
        for (const auto &row : readJsonl(eventsPath))
            out.push_back(nj::getObjectOrEmpty(row, "data"));
        return out;
    };
    const auto findEvent = [](const std::vector<nj::Json> &events, const std::string &item, const std::string &kind) -> std::optional<nj::Json> {
        for (const auto &ev : events) {
            if (nj::getString(ev, "item") == item && nj::getString(ev, "kind") == kind)
                return ev;
        }
        return std::nullopt;
    };

    auto *backend = new FakeBackend();
    backend->allowServiceHandoff = true;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    const auto clearResolver = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    player.resetQueue({
        makeExtTrack(id, "item-1", "Track 1"),
        makeExtTrack(id, "item-2", "Track 2"),
        makeExtTrack(id, "item-3", "Track 3"),
    });
    player.playAt(0);
    NT_VERIFY(nt::waitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();

    // 1. Ordinary non-prospective start delivers `started` without `prospective`.
    NT_VERIFY(nt::waitFor([&] { return findEvent(deliveredData(), "item-1", "started").has_value(); }, 5000));
    const nj::Json start1 = *findEvent(deliveredData(), "item-1", "started");
    const std::string session1 = nj::getString(start1, "session");
    NT_VERIFY(!session1.empty());
    NT_VERIFY2(!start1.contains("prospective"), "Non-prospective started event must omit prospective");
    NT_VERIFY(!start1.contains("gapless_from"));

    // 2. Advancing near end of Track 1 arms Track 2 and commits + delivers a prospective start.
    NT_VERIFY(nt::waitFor([&] { return !backend->m_preparedOpeningKey.empty(); }, 5000));
    backend->advancePosition(175000);
    NT_VERIFY(nt::waitFor([&] {
        return backend->m_handoffArmed && findEvent(deliveredData(), "item-2", "started").has_value();
    }, 5000));

    const nj::Json start2 = *findEvent(deliveredData(), "item-2", "started");
    const std::string session2 = nj::getString(start2, "session");
    NT_VERIFY(!session2.empty());
    NT_VERIFY(session2 != session1);
    NT_COMPARE(nj::getString(start2, "gapless_from"), session1);
    NT_VERIFY2(nj::getValue(start2, "prospective").is_boolean() && nj::getBool(start2, "prospective"),
             "Armed gapless successor started event must carry prospective: true");
    NT_COMPARE(nj::getInt64(start2, "audible_ms"), std::int64_t(0));
    NT_COMPARE(nj::getInt64(start2, "position_ms"), std::int64_t(0));

    // Verify persisted outbox payload retains prospective: true across storage.
    const auto persisted = fx.outboxEvents(id);
    const auto persistedStart2 = findEvent(persisted, "item-2", "started");
    NT_VERIFY(persistedStart2.has_value());
    NT_VERIFY(nj::getValue(*persistedStart2, "prospective").is_boolean() && nj::getBool(*persistedStart2, "prospective"));

    // 3. Disarming the armed successor settles it with ended(replaced) and zero audible time.
    player.removeRows({1});
    NT_VERIFY(!backend->m_handoffArmed);
    NT_VERIFY(nt::waitFor([&] {
        return findEvent(deliveredData(), "item-2", "ended").has_value();
    }, 5000));
    const nj::Json end2 = *findEvent(deliveredData(), "item-2", "ended");
    NT_COMPARE(nj::getString(end2, "session"), session2);
    NT_COMPARE(nj::getString(end2, "reason"), "replaced");
    NT_COMPARE(nj::getInt64(end2, "audible_ms"), std::int64_t(0));
    NT_COMPARE(nj::getInt64(end2, "position_ms"), std::int64_t(0));
    NT_VERIFY2(!end2.contains("prospective"), "ended(replaced) must omit prospective");

    // 4. Arming Track 3 and completing the natural gapless handoff ends Track 1 naturally
    //    and confirms Track 3 without emitting a duplicate started event.
    NT_VERIFY(nt::waitFor([&] { return !backend->m_preparedOpeningKey.empty(); }, 5000));
    backend->advancePosition(176000);
    NT_VERIFY(nt::waitFor([&] {
        return backend->m_handoffArmed && findEvent(deliveredData(), "item-3", "started").has_value();
    }, 5000));
    const nj::Json start3 = *findEvent(deliveredData(), "item-3", "started");
    const std::string session3 = nj::getString(start3, "session");
    NT_COMPARE(nj::getString(start3, "gapless_from"), session1);
    NT_VERIFY(nj::getValue(start3, "prospective").is_boolean() && nj::getBool(start3, "prospective"));

    backend->triggerGaplessAdvance();
    NT_VERIFY(nt::waitFor([&] { return findEvent(deliveredData(), "item-1", "ended").has_value(); }, 5000));
    const nj::Json end1 = *findEvent(deliveredData(), "item-1", "ended");
    NT_COMPARE(nj::getString(end1, "session"), session1);
    NT_COMPARE(nj::getString(end1, "reason"), "natural");
    NT_VERIFY(!end1.contains("prospective"));
    NT_COMPARE(player.currentPlaybackSessionId(), session3);

    player.stop();
    NT_VERIFY(nt::waitFor([&] { return findEvent(deliveredData(), "item-3", "ended").has_value(); }, 5000));
    const nj::Json end3 = *findEvent(deliveredData(), "item-3", "ended");
    NT_COMPARE(nj::getString(end3, "session"), session3);
    NT_VERIFY(!end3.contains("prospective"));
    player.setMediaResolver(nullptr);
    NT_VERIFY(fx.close());

    // 5. Restart recovery on an un-ended prospective start preserves prospective: true on the
    //    persisted started row and omits prospective from the synthesized ended(interrupted) row.
    {
        nt::TempDir boxDir;
        NT_VERIFY(boxDir.isValid());
        const std::string dbPath = (boxDir.path() / "outbox.sqlite").string();
        const std::string idStd = id;
        {
            ExtensionOutbox box(dbPath);
            auto initDone = std::make_shared<std::optional<bool>>();
            box.initialize([initDone](bool ok, std::string) { *initDone = ok; });
            NT_VERIFY(nt::waitFor([initDone] { return initDone->has_value() && **initDone; }, 5000));
            auto appDone = std::make_shared<std::optional<bool>>();
            box.append(idStd, start2, [appDone](bool ok, std::string) { *appDone = ok; });
            NT_VERIFY(nt::waitFor([appDone] { return appDone->has_value() && **appDone; }, 5000));
            auto shutDone = std::make_shared<bool>(false);
            box.shutdown([shutDone] { *shutDone = true; });
            NT_VERIFY(nt::waitFor([shutDone] { return *shutDone; }, 5000));
        }
        {
            ExtensionOutbox reopened(dbPath);
            auto initDone = std::make_shared<std::optional<bool>>();
            reopened.initialize([initDone](bool ok, std::string) { *initDone = ok; });
            NT_VERIFY(nt::waitFor([initDone] { return initDone->has_value() && **initDone; }, 5000));
            auto pending = std::make_shared<std::optional<std::vector<ExtensionOutboxEvent>>>();
            reopened.pending(idStd, 0, 16, [pending](std::vector<ExtensionOutboxEvent> rows, std::string err) {
                if (err.empty()) *pending = std::move(rows);
            });
            NT_VERIFY(nt::waitFor([pending] { return pending->has_value(); }, 5000));
            NT_COMPARE(pending->value().size(), std::size_t{2});
            const nj::Json persistedStarted = (pending->value().at(0).data);
            const nj::Json recoveredEnded = (pending->value().at(1).data);
            NT_COMPARE(nj::getString(persistedStarted, "kind"), "started");
            NT_VERIFY(nj::getValue(persistedStarted, "prospective").is_boolean() && nj::getBool(persistedStarted, "prospective"));
            NT_COMPARE(nj::getString(recoveredEnded, "kind"), "ended");
            NT_COMPARE(nj::getString(recoveredEnded, "reason"), "interrupted");
            NT_VERIFY(nj::getBool(recoveredEnded, "recovered"));
            NT_VERIFY2(!recoveredEnded.contains("prospective"), "Recovered ended event must omit prospective");
            auto shutDone = std::make_shared<bool>(false);
            reopened.shutdown([shutDone] { *shutDone = true; });
            NT_VERIFY(nt::waitFor([shutDone] { return *shutDone; }, 5000));
        }
    }
}

void ExtensionLeasesReportingTest::armedPreparedHandleRefreshesBeforeExpiryKeepsGapless()
{
    class HandoffBackend final : public PlaybackBackend {
    public:
        HandoffBackend() = default;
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
        void prepareNext(const std::string &url) override { m_prepared = url; }
        void pause() override { if (m_hasSource) setState(State::Paused); }
        void resume() override { if (m_hasSource) setState(State::Playing); }
        void stop() override
        {
            noteTransportRequest();
            m_hasSource = false;
            m_current.clear();
            m_prepared.clear();
            m_position = 0;
            m_armedGen = 0;
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            discardPreparedServiceOpening();
            setState(State::Stopped);
        }
        void seek(std::int64_t positionMs) override
        {
            noteTransportRequest();
            m_position = std::max<std::int64_t>(0, positionMs);
            positionChanged(m_position);
        }
        void setVolume(double) override {}
        State state() const override { return m_state; }
        bool hasSource() const override { return m_hasSource; }
        std::int64_t position() const override { return m_position; }
        std::int64_t duration() const override { return m_duration; }

        bool canArmServiceHandoff() const override { return m_state == State::Playing && !m_boundaryClosed; }
        bool armServiceHandoff(std::uint64_t generation, std::uint64_t) override
        {
            if (m_armedGen != 0 || !canArmServiceHandoff() || m_preparedOpeningUrl.empty()) return false;
            m_armedGen = generation;
            ++armCalls;
            return true;
        }
        void withdrawServiceHandoff() override
        {
            if (m_armedGen != 0) {
                m_armedGen = 0;
                ++withdrawCalls;
            }
        }
        void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
        {
            discardPreparedServiceOpening();
            m_preparedOpeningUrl = url;
            m_preparedOpeningKey = info.openingKey;
            m_preparedReadFinished = info.readFinished;
            serviceOpeningReady(info.openingKey);
        }
        bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override
        {
            return !m_preparedOpeningUrl.empty() && url == m_preparedOpeningUrl
                && (openingKey.empty() || openingKey == m_preparedOpeningKey);
        }
        void discardPreparedServiceOpening() override
        {
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            if (auto cb = std::exchange(m_preparedReadFinished, {})) cb();
        }
        void purgeServiceOpenings(const std::string &, const std::string &, const std::string &) override
        {
            discardPreparedServiceOpening();
        }

        void advancePosition(std::int64_t posMs)
        {
            m_position = posMs;
            positionChanged(posMs);
        }
        void triggerFirstAudio() { firstAudioRendered(std::exchange(m_timingAttempt, 0)); }
        void triggerServiceHandoff()
        {
            NT_VERIFY(m_armedGen != 0);
            m_armedGen = 0;
            m_current = m_preparedOpeningUrl;
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            m_activeReadFinished = std::exchange(m_preparedReadFinished, {});
            m_position = 0;
            preparedTrackStarted();
        }
        void triggerNaturalEnd()
        {
            m_boundaryClosed = true;
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            finished();
            m_boundaryClosed = false;
        }

        std::vector<std::string> playUrls;
        std::string m_current;
        std::string m_prepared;
        std::string m_preparedOpeningUrl;
        std::string m_preparedOpeningKey;
        std::function<void()> m_preparedReadFinished;
        std::function<void()> m_activeReadFinished;
        State m_state = State::Stopped;
        bool m_hasSource = false;
        bool m_boundaryClosed = false;
        std::int64_t m_position = 0;
        std::int64_t m_duration = 180000;
        std::uint64_t m_timingAttempt = 0;
        std::uint64_t m_armedGen = 0;
        int armCalls = 0;
        int withdrawCalls = 0;

    private:
        void setState(State next)
        {
            if (m_state == next) return;
            m_state = next;
            stateChanged(next);
        }
    };

    class CapacityGuardResolver final : public MediaResolver {
    public:
        struct PendingResolve {
            Async::RequestId id = 0;
            Track track;
            ResolvePurpose purpose = ResolvePurpose::Play;
            Done done;
        };

        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
        {
            return resolve(track, purpose, QualityPolicy{}, std::move(done));
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, const QualityPolicy &, Done done,
                                 std::uint64_t = 0) override
        {
            const Async::RequestId id = ++nextReqId;
            const int projected = static_cast<int>(liveLeases.size() + pending.size() + 1);
            maxProjectedLeases = std::max(maxProjectedLeases, projected);
            resolvePurposes.push_back({track.queueOccurrenceId, purpose});
            pending.push_back({id, track, purpose, std::move(done)});
            return id;
        }
        void cancel(Async::RequestId request) override
        {
            pending.erase(std::remove_if(pending.begin(), pending.end(),
                                         [request](const PendingResolve &p) { return p.id == request; }),
                          pending.end());
        }
        bool requiresPlaybackAdmission(const Track &) const override { return true; }
        void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
        {
            admittedEvents.push_back(event);
            done(true, {});
        }
        bool sourceIsCurrent(const PlayableSource &source) const override
        {
            return !source.lease.valid() || liveLeases.contains(source.lease.leaseId);
        }
        bool promoteSource(PlayableSource &source) override
        {
            if (!sourceIsCurrent(source)) return false;
            source.lease.speculative = false;
            const std::string leaseQ = source.lease.leaseId;
            if (source.lease.valid()) {
                liveLeases[leaseQ].speculative = false;
            }
            for (auto it = liveReads.begin(); it != liveReads.end(); ++it) {
                if (it->second.leaseId == leaseQ) it->second.speculative = false;
            }
            return true;
        }
        void releaseLease(const MediaLease &lease) override
        {
            if (!lease.valid()) return;
            const std::string leaseQ = lease.leaseId;
            releasedLeases.push_back(leaseQ);
            liveLeases.erase(leaseQ);
        }
        std::optional<std::uint64_t> beginRead(const PlayableSource &source, bool speculative) override
        {
            if (speculative) {
                if (static_cast<int>(liveReads.size()) >= concurrentReads) return std::nullopt;
                const int specCount = static_cast<int>(std::ranges::count_if(liveReads, [](const auto &kv) { return kv.second.speculative; }));
                if (specCount >= concurrentReads - 1) return std::nullopt;
            }
            const std::uint64_t token = ++nextReadToken;
            liveReads[token] = {source.lease.leaseId, speculative};
            maxConcurrentReads = std::max<int>(maxConcurrentReads, static_cast<int>(liveReads.size()));
            return token;
        }
        void endRead(const std::string &, std::uint64_t reservation) override
        {
            liveReads.erase(reservation);
        }

        std::string completeNext(const std::string &url, std::int64_t expiresAtMs, const std::string &streamTag = {})
        {
            assert(!pending.empty());
            auto req = std::move(pending.front());
            pending.erase(pending.begin());
            const std::string leaseId = "lease-" + std::to_string(++nextLeaseNum);
            PlayableSource src;
            src.url = url;
            src.expiresAtMs = expiresAtMs;
            src.local = false;
            src.extensionId = "example.refresh";
            src.connectionId = "conn-1";
            src.connectionGeneration = 1;
            src.processGeneration = 1;
            src.deliveryKind = "loopback-gateway";
            src.mediaPath = req.track.path;
            src.queueOccurrenceId = req.track.queueOccurrenceId;
            src.reportContext = muzaiten::native::Json{
                {"stream_id", std::string(streamTag.empty() ? leaseId : streamTag)},
            };
            src.lease = {src.extensionId, leaseId, req.track.queueOccurrenceId, src.connectionId, 1, 1, expiresAtMs,
                         req.purpose != ResolvePurpose::Play && req.purpose != ResolvePurpose::Revalidate};
            liveLeases[leaseId] = src.lease;
            maxConcurrentLeases = std::max<int>(maxConcurrentLeases, static_cast<int>(liveLeases.size()));
            req.done({req.id, 0, Async::Status::Ok, std::move(src), {}});
            return leaseId;
        }

        void failNext(const std::string &code = "source_unavailable")
        {
            assert(!pending.empty());
            auto req = std::move(pending.front());
            pending.erase(pending.begin());
            req.done({req.id, 0, Async::Status::Failed, {}, {code, "Refresh failed"}});
        }

        struct ReadEntry {
            std::string leaseId;
            bool speculative = false;
        };

        int peakLiveLeases = 2;
        int concurrentReads = 2;
        int maxConcurrentLeases = 0;
        int maxProjectedLeases = 0;
        int maxConcurrentReads = 0;
        Async::RequestId nextReqId = 0;
        std::uint64_t nextReadToken = 0;
        int nextLeaseNum = 0;
        std::vector<PendingResolve> pending;
        std::vector<std::pair<std::string, ResolvePurpose>> resolvePurposes;
        std::vector<PlaybackSessionEvent> admittedEvents;
        std::unordered_map<std::string, MediaLease> liveLeases;
        std::unordered_map<std::uint64_t, ReadEntry> liveReads;
        std::vector<std::string> releasedLeases;
    };

    // Part 1: Already-armed successor nears expiry before boundary -> refreshes via Revalidate,
    // keeps gapless service handoff (not a fresh start), emits no duplicate prospective started,
    // and never leaks or double-holds a lease beyond peak_live_leases = 2.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        std::int64_t fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        std::vector<PlaybackSessionEvent> sessionEvents;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack("example.refresh", "track-a", "Track A"),
            makeExtTrack("example.refresh", "track-b", "Track B"),
        });
        const std::string occB = player.queue().at(1).queueOccurrenceId;
        player.playAt(0);
        NT_COMPARE(resolver.pending.size(), 1);
        const std::string leaseA = resolver.completeNext("http://127.0.0.1/a", fakeClock + 3'600'000);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        NT_COMPARE(backend->playUrls.size(), 1);
        const std::string sessionA = player.currentPlaybackSessionId();
        NT_VERIFY(!sessionA.empty());

        backend->triggerFirstAudio();
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::PrepareNext);
        const std::int64_t initialBExpiry = fakeClock + 225'000;
        const std::string leaseB1 = resolver.completeNext("http://127.0.0.1/b-v1", initialBExpiry, "b-v1");
        NT_VERIFY(!player.hasArmedServiceHandoff());

        // Enter the 8s arming window with enough margin above requiredUntil (210s < 225s) to arm.
        fakeClock += 172'000;
        backend->advancePosition(172'000);
        NT_VERIFY(player.hasArmedServiceHandoff());
        NT_COMPARE(backend->armCalls, 1);
        NT_COMPARE(resolver.admittedEvents.size(), 2); // Track A + prospective Track B
        const std::string sessionB = resolver.admittedEvents.back().sessionId;
        NT_COMPARE(resolver.admittedEvents.back().gaplessFrom, sessionA);

        // Time advances while armed so initialBExpiry is within the refresh lead window of requiredUntil.
        fakeClock += 12'000;
        backend->advancePosition(172'500);
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        NT_COMPARE(resolver.pending.front().track.queueOccurrenceId, occB);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(!resolver.liveLeases.contains(leaseB1));
        NT_VERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);
        NT_VERIFY(resolver.maxConcurrentLeases <= resolver.peakLiveLeases);

        const std::string refreshedUrl("http://127.0.0.1/b-v2");
        const std::string leaseB2 = resolver.completeNext(refreshedUrl, fakeClock + 3'600'000, "b-v2");
        NT_VERIFY(player.hasArmedServiceHandoff());
        NT_COMPARE(backend->armCalls, 2);
        NT_COMPARE(backend->m_preparedOpeningUrl, refreshedUrl);
        // Re-arming after refresh must NOT commit a second prospective started or settle the first one.
        NT_COMPARE(resolver.admittedEvents.size(), 2);
        NT_VERIFY(std::ranges::none_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionB && ev.kind == PlaybackSessionEvent::Kind::Ended;
        }));

        // Advance past the old handle's expiry and cross the boundary via gapless service handoff.
        fakeClock = initialBExpiry + 5'000;
        backend->triggerServiceHandoff();
        NT_COMPARE(backend->playUrls.size(), 1); // Service handoff, not a fresh play().
        NT_COMPARE(player.currentOccurrenceId(), occB);
        NT_COMPARE(player.activeSource().url, refreshedUrl);
        NT_COMPARE(player.activeSource().lease.leaseId, leaseB2);
        NT_COMPARE(player.currentPlaybackSessionId(), sessionB);
        NT_COMPARE(resolver.admittedEvents.size(), 2);
        const int startedForB = static_cast<int>(std::ranges::count_if(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.occurrenceId == occB && ev.kind == PlaybackSessionEvent::Kind::Started;
        }));
        NT_COMPARE(startedForB, 1);
        NT_VERIFY(std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionA
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Natural;
        }));

        player.stop();
        nj::EventLoop::requireCurrent().runOnce(0);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseA));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB2));
        NT_VERIFY(resolver.liveLeases.empty());
        NT_VERIFY(resolver.liveReads.empty());
        NT_VERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);
        NT_VERIFY(resolver.maxConcurrentReads <= resolver.concurrentReads);
    }

    // Part 2: Unarmed prepared successor whose handle expires before the arming window
    // is refreshed ahead of the boundary and still completes as a gapless service handoff.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        std::int64_t fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack("example.refresh", "long-a", "Long A"),
            makeExtTrack("example.refresh", "short-b", "Short B"),
        });
        const std::string occB = player.queue().at(1).queueOccurrenceId;
        player.playAt(0);
        const std::string leaseA = resolver.completeNext("http://127.0.0.1/long-a", fakeClock + 3'600'000);
        backend->triggerFirstAudio();
        const std::string leaseB1 = resolver.completeNext("http://127.0.0.1/short-b-v1", fakeClock + 60'000);

        // Approaching the boundary well after leaseB1 expired: proactively refreshes before arming.
        fakeClock += 165'000;
        backend->advancePosition(165'000);
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);

        const std::string refreshedUrl("http://127.0.0.1/short-b-v2");
        const std::string leaseB2 = resolver.completeNext(refreshedUrl, fakeClock + 3'600'000);

        fakeClock += 8'000;
        backend->advancePosition(173'000);
        NT_VERIFY(player.hasArmedServiceHandoff());
        NT_COMPARE(resolver.admittedEvents.size(), 2);

        backend->triggerServiceHandoff();
        NT_COMPARE(backend->playUrls.size(), 1);
        NT_COMPARE(player.currentOccurrenceId(), occB);
        NT_COMPARE(player.activeSource().url, refreshedUrl);
        NT_COMPARE(player.activeSource().lease.leaseId, leaseB2);

        player.stop();
        nj::EventLoop::requireCurrent().runOnce(0);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseA));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB2));
        NT_VERIFY(resolver.liveLeases.empty());
        NT_VERIFY(resolver.liveReads.empty());
    }

    // Part 3: Failed pre-expiry refresh settles the unused prospective started cleanly
    // and leaves today's fresh boundary Revalidate fallback intact.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        std::int64_t fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        std::vector<PlaybackSessionEvent> sessionEvents;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto detach = nt::makeScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack("example.refresh", "fail-a", "Fail A"),
            makeExtTrack("example.refresh", "fail-b", "Fail B"),
        });
        const std::string occB = player.queue().at(1).queueOccurrenceId;
        player.playAt(0);
        const std::string leaseA = resolver.completeNext("http://127.0.0.1/fail-a", fakeClock + 3'600'000);
        backend->triggerFirstAudio();
        const std::string leaseB1 = resolver.completeNext("http://127.0.0.1/fail-b-v1", fakeClock + 225'000);

        fakeClock += 172'000;
        backend->advancePosition(172'000);
        NT_VERIFY(player.hasArmedServiceHandoff());
        const std::string abandonedSessionB = resolver.admittedEvents.back().sessionId;

        fakeClock += 12'000;
        backend->advancePosition(172'500);
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        resolver.failNext("source_unavailable");
        NT_VERIFY(!player.hasArmedServiceHandoff());
        NT_VERIFY(std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == abandonedSessionB
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Replaced
                && ev.audibleMs == 0 && ev.positionMs == 0;
        }));

        // Subsequent position updates must not spin-retry a failed refresh.
        backend->advancePosition(173'000);
        NT_VERIFY(resolver.pending.empty());

        // At natural end, today's fallback resolves Track B fresh with ResolvePurpose::Revalidate.
        backend->triggerNaturalEnd();
        NT_COMPARE(resolver.pending.size(), 1);
        NT_COMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        NT_COMPARE(resolver.pending.front().track.queueOccurrenceId, occB);
        const std::string leaseB2 = resolver.completeNext("http://127.0.0.1/fail-b-fallback", fakeClock + 3'600'000);
        NT_COMPARE(backend->playUrls.size(), 2);
        NT_COMPARE(player.currentOccurrenceId(), occB);
        NT_COMPARE(player.activeSource().lease.leaseId, leaseB2);

        player.stop();
        nj::EventLoop::requireCurrent().runOnce(0);
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseA));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB1));
        NT_VERIFY(vecContains(resolver.releasedLeases, leaseB2));
        NT_VERIFY(resolver.liveLeases.empty());
        NT_VERIFY(resolver.liveReads.empty());
    }
}

void ExtensionLeasesReportingTest::mediaResolverConfinesLocalFileUrls()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string allowedDir = (dir.path() / "allowed").string();
    const std::string outsideDir = (dir.path() / "outside").string();
    std::error_code mkEc;
    fs::create_directories(allowedDir, mkEc);
    NT_VERIFY(!mkEc);
    fs::create_directories(outsideDir, mkEc);
    NT_VERIFY(!mkEc);
    const std::string insideFile = (fs::path(allowedDir) / "track.wav").string();
    const std::string outsideFile = (fs::path(outsideDir) / "secret.wav").string();
    const std::string escapeLink = (fs::path(allowedDir) / "escape.wav").string();
    for (const std::string &fp : {insideFile, outsideFile}) {
        NT_VERIFY(nt::writeFile(fp, "RIFF"));
    }
    fs::create_symlink(outsideFile, escapeLink, mkEc);
    NT_VERIFY(!mkEc);

    const auto expiry = currentEpochMs() + 600000;
    std::string returnedUrl;
    ExtensionMediaHooks hooks;
    hooks.allowedLocalRoots = [&](const std::string &) { return std::vector<std::string>{allowedDir}; };
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        const nj::Json handle{{"url", returnedUrl},
                                 {"expires_at_ms", expiry},
                                 {"report_context", nj::Json::object()}};
        done({1, 0, Async::Status::Ok, (nj::Json{{"handle", handle}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const Track track = makeExtTrack("example.local", "song-1");
    const auto resolveUrl = [&](const std::string &urlText) {
        returnedUrl = urlText;
        Async::Result<PlayableSource> res;
        resolver.resolve(track, ResolvePurpose::Play, QualityPolicy{}, [&](auto r) { res = std::move(r); });
        return res;
    };

    // Regular file inside allowedLocalRoots succeeds.
    NT_VERIFY(resolveUrl("file://" + insideFile).ok());
    // File outside allowedLocalRoots is rejected.
    NT_COMPARE(resolveUrl("file://" + outsideFile).error.code, std::string("invalid_media_handle"));
    // Symlink inside allowedLocalRoots pointing outside is rejected.
    NT_COMPARE(resolveUrl("file://" + escapeLink).error.code, std::string("invalid_media_handle"));
    // Special device file /dev/zero is rejected.
    NT_COMPARE(resolveUrl("file:///dev/zero").error.code, std::string("invalid_media_handle"));
}

NT_MAIN(ExtensionLeasesReportingTest)
