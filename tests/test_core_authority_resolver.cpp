#include "app/StoreGeneration.h"
#include "authority/AuthorityClient.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <array>
#include <atomic>
#include <csignal>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace authority = muzaiten::authority;
namespace domain = muzaiten::domain;
namespace md = muzaiten::musicdata;
using muzaiten::native::Json;

namespace {

constexpr auto kUuidSame = "11111111-2222-4333-8444-555555555555";
constexpr auto kUuidRedirectOld = "22222222-3333-4444-8555-666666666666";
constexpr auto kUuidRedirectNew = "33333333-4444-4555-8666-777777777777";
constexpr auto kUuidRateLimited = "44444444-5555-4666-8777-888888888888";
constexpr auto kUuidNotFound = "55555555-6666-4777-8888-999999999999";
constexpr auto kUuidUnavailable = "66666666-7777-4888-8999-aaaaaaaaaaaa";
constexpr auto kUuidLongWait = "99999999-aaaa-4bbb-8ccc-dddddddddddd";
constexpr auto kUuidDropped = "88888888-9999-4aaa-8bbb-cccccccccccc";
constexpr auto kAcoustIdTrack = "77777777-8888-4999-8aaa-bbbbbbbbbbbb";

std::int64_t currentEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string envStr(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

std::string trimAscii(std::string_view sv)
{
    std::size_t first = 0;
    while (first < sv.size() && (sv[first] == ' ' || sv[first] == '\t' || sv[first] == '\r' || sv[first] == '\n')) {
        ++first;
    }
    std::size_t last = sv.size();
    while (last > first && (sv[last - 1] == ' ' || sv[last - 1] == '\t' || sv[last - 1] == '\r' || sv[last - 1] == '\n')) {
        --last;
    }
    return std::string(sv.substr(first, last - first));
}

std::vector<std::string_view> splitLines(std::string_view text)
{
    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            lines.push_back(text.substr(pos));
            break;
        }
        lines.push_back(text.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return lines;
}

std::string percentDecodeForm(std::string_view sv)
{
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    std::string out;
    out.reserve(sv.size());
    for (std::size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '+') {
            out.push_back(' ');
        } else if (sv[i] == '%' && i + 2 < sv.size()) {
            const int hi = hexVal(sv[i + 1]);
            const int lo = hexVal(sv[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
            out.push_back(sv[i]);
        } else {
            out.push_back(sv[i]);
        }
    }
    return out;
}

std::unordered_map<std::string, std::string> parseFormQuery(std::string_view body)
{
    std::unordered_map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos < body.size()) {
        const std::size_t amp = body.find('&', pos);
        const std::string_view pair = (amp == std::string_view::npos) ? body.substr(pos) : body.substr(pos, amp - pos);
        const std::size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            out[percentDecodeForm(pair.substr(0, eq))] = percentDecodeForm(pair.substr(eq + 1));
        } else if (!pair.empty()) {
            out[percentDecodeForm(pair)] = {};
        }
        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }
    return out;
}

// Loopback HTTP server running on its own thread with a native EventLoop so
// synchronous CLI or client calls never deadlock waiting for the test main thread.
class MockAuthorityServer final {
public:
    MockAuthorityServer()
    {
        std::promise<std::uint16_t> ready;
        auto fut = ready.get_future();
        m_thread = std::thread([this, ready = std::move(ready)]() mutable {
            muzaiten::native::EventLoop loop;
            muzaiten::native::EventLoopScope scope(&loop);
            m_loop.store(&loop, std::memory_order_release);

            nt::TestTcpServer server;
            std::vector<std::unique_ptr<nt::TestSocket>> clients;
            server.onNewConnection([&] {
                while (auto peer = server.nextPendingConnection()) {
                    nt::TestSocket *socket = peer.get();
                    clients.push_back(std::move(peer));
                    auto buffer = std::make_shared<std::string>();
                    socket->onReadyRead([this, socket, buffer] {
                        buffer->append(socket->readAll());
                        const std::size_t headerEnd = buffer->find("\r\n\r\n");
                        if (headerEnd == std::string::npos) {
                            return;
                        }
                        const std::string headerBlock = buffer->substr(0, headerEnd);
                        std::size_t contentLength = 0;
                        for (const std::string_view line : splitLines(headerBlock)) {
                            const std::string lower = muzaiten::native::toLowerAscii(trimAscii(line));
                            if (lower.starts_with("content-length:")) {
                                contentLength = static_cast<std::size_t>(std::strtoull(lower.c_str() + 15, nullptr, 10));
                            }
                        }
                        if (buffer->size() < headerEnd + 4 + contentLength) {
                            return;
                        }
                        const std::string body = buffer->substr(headerEnd + 4, contentLength);
                        handleRequest(socket, headerBlock, body);
                        socket->disconnectFromHost();
                    });
                }
            });
            (void)server.listen(0);
            const std::uint16_t boundPort = server.serverPort();
            m_port.store(boundPort, std::memory_order_release);
            ready.set_value(boundPort);

            loop.run();
            server.close();
            clients.clear();
            m_loop.store(nullptr, std::memory_order_release);
        });
        (void)fut.get();
    }

    ~MockAuthorityServer()
    {
        if (auto *loop = m_loop.load(std::memory_order_acquire)) {
            loop->quit();
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
    }

    std::uint16_t port() const { return m_port.load(std::memory_order_acquire); }
    std::string musicBrainzBaseUrl() const { return "http://127.0.0.1:" + std::to_string(port()) + "/ws/2"; }
    std::string acoustIdUrl() const { return "http://127.0.0.1:" + std::to_string(port()) + "/v2/lookup"; }
    int rateLimitHits() const { return m_rateLimitHits.load(); }
    int etagNotModifiedHits() const { return m_etagHits.load(); }
    int longWaitHits() const { return m_longWaitHits.load(); }
    int droppedHits() const { return m_droppedHits.load(); }
    int acoustIdHits() const { return m_acoustIdHits.load(); }

private:
    void writeResponse(nt::TestSocket *socket, int status, std::string_view reason,
        std::string_view body, const std::vector<std::pair<std::string, std::string>> &extraHeaders = {})
    {
        std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
        out += "Content-Type: application/json\r\n";
        out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
        out += "Connection: close\r\n";
        for (const auto &[k, v] : extraHeaders) {
            out += k + ": " + v + "\r\n";
        }
        out += "\r\n";
        out.append(body.data(), body.size());
        socket->write(out);
        socket->flush();
    }

    void handleRequest(nt::TestSocket *socket, std::string_view headerBlock, std::string_view body)
    {
        const auto lines = splitLines(headerBlock);
        if (lines.empty()) {
            writeResponse(socket, 400, "Bad Request", R"({"error":"bad request"})");
            return;
        }
        const std::string firstLine = trimAscii(lines.front());
        const std::size_t sp1 = firstLine.find(' ');
        if (sp1 == std::string::npos) {
            writeResponse(socket, 400, "Bad Request", R"({"error":"bad request"})");
            return;
        }
        const std::size_t sp2 = firstLine.find(' ', sp1 + 1);
        const std::string method = firstLine.substr(0, sp1);
        const std::string target = (sp2 == std::string::npos) ? firstLine.substr(sp1 + 1) : firstLine.substr(sp1 + 1, sp2 - sp1 - 1);

        std::string ifNoneMatch;
        for (std::size_t i = 1; i < lines.size(); ++i) {
            const std::string line = trimAscii(lines[i]);
            if (muzaiten::native::toLowerAscii(line).starts_with("if-none-match:")) {
                ifNoneMatch = trimAscii(std::string_view(line).substr(14));
            }
        }

        if (method == "POST" && target.starts_with("/v2/lookup")) {
            // The first lookup loses its connection and the second meets a busy service.
            const int hit = ++m_acoustIdHits;
            if (hit == 1) return;
            if (hit == 2) {
                writeResponse(socket, 503, "Service Unavailable", R"({"status":"error"})", {{"Retry-After", "0"}});
                return;
            }
            const auto form = parseFormQuery(body);
            const auto clientIt = form.find("client");
            const auto fpIt = form.find("fingerprint");
            if (clientIt == form.end() || clientIt->second != "test-key"
                || fpIt == form.end() || fpIt->second.empty()) {
                writeResponse(socket, 200, "OK",
                    R"({"status":"error","error":{"code":4,"message":"invalid API key"}})");
                return;
            }
            const std::string resp = std::string(R"({"status":"ok","results":[{"id":")")
                + kAcoustIdTrack
                + R"(","score":0.97,"recordings":[{"id":")"
                + kUuidSame
                + R"("}]}]})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }

        const std::size_t qPos = target.find('?');
        const std::string path = (qPos != std::string::npos) ? target.substr(0, qPos) : target;
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidSame) {
            if (ifNoneMatch == "\"mb-same-v1\"") {
                ++m_etagHits;
                writeResponse(socket, 304, "Not Modified", {}, {{"ETag", "\"mb-same-v1\""}});
                return;
            }
            const std::string resp = std::string(R"({"id":")") + kUuidSame
                + R"(","title":"Authority Canonical Song","length":12000,"isrcs":["USRC17607839"]})";
            writeResponse(socket, 200, "OK", resp, {{"ETag", "\"mb-same-v1\""}});
            return;
        }
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidRedirectOld) {
            const std::string resp = std::string(R"({"id":")") + kUuidRedirectNew
                + R"(","title":"Merged Canonical Recording","length":12000,"isrcs":["GBAYE0601498"]})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidRateLimited) {
            const int hit = ++m_rateLimitHits;
            if (hit == 1) {
                writeResponse(socket, 429, "Too Many Requests", R"({"error":"slow down"})", {{"Retry-After", "0"}});
                return;
            }
            const std::string resp = std::string(R"({"id":")") + kUuidRateLimited
                + R"(","title":"Recovered After 429","length":12000})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidLongWait) {
            ++m_longWaitHits;
            writeResponse(socket, 429, "Too Many Requests", R"({"error":"slow down"})", {{"Retry-After", "60"}});
            return;
        }
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidDropped) {
            if (++m_droppedHits == 1) return;
            const std::string resp = std::string(R"({"id":")") + kUuidDropped
                + R"(","title":"Recovered After Disconnect","length":12000})";
            writeResponse(socket, 200, "OK", resp);
            return;
        }
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidNotFound) {
            writeResponse(socket, 404, "Not Found", R"({"error":"Not Found"})");
            return;
        }
        if (method == "GET" && path == std::string("/ws/2/recording/") + kUuidUnavailable) {
            writeResponse(socket, 503, "Service Unavailable", R"({"error":"Service Unavailable"})",
                {{"Retry-After", "0"}});
            return;
        }
        writeResponse(socket, 404, "Not Found", R"({"error":"unknown path"})");
    }

    std::thread m_thread;
    std::atomic<muzaiten::native::EventLoop *> m_loop{nullptr};
    std::atomic<std::uint16_t> m_port{0};
    std::atomic<int> m_rateLimitHits{0};
    std::atomic<int> m_etagHits{0};
    std::atomic<int> m_longWaitHits{0};
    std::atomic<int> m_droppedHits{0};
    std::atomic<int> m_acoustIdHits{0};
};

std::string melodyExpr()
{
    return "aevalsrc='0.3*(between(t,0,3)*sin(2*PI*261.63*t)+between(t,3,6)*sin(2*PI*293.66*t)+between(t,6,9)*sin(2*PI*220.00*t)+between(t,9,12)*sin(2*PI*196.00*t))"
           "+0.25*(between(t,0,3)*sin(2*PI*329.63*t)+between(t,3,6)*sin(2*PI*369.99*t)+between(t,6,9)*sin(2*PI*261.63*t)+between(t,9,12)*sin(2*PI*246.94*t))"
           "+0.2*(between(t,0,3)*sin(2*PI*392.00*t)+between(t,3,6)*sin(2*PI*440.00*t)+between(t,6,9)*sin(2*PI*329.63*t)+between(t,9,12)*sin(2*PI*293.66*t))':s=48000:d=12";
}

bool renderAudio(const std::filesystem::path &path, const std::vector<std::string> &codecArgs,
    std::string_view title, std::string_view artist, std::string_view album, std::string_view mbid = {})
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::vector<std::string> args{"-y", "-v", "error", "-f", "lavfi", "-i", melodyExpr(),
        "-ac", "2", "-threads", "1"};
    for (const auto &ca : codecArgs) {
        args.push_back(ca);
    }
    args.push_back(path.string());
    const auto res = nt::runProcess("ffmpeg", std::move(args), 30000);
    if (!res.ok()) {
        std::fprintf(stderr, "ffmpeg failed: %s\n", res.stderrData.c_str());
        return false;
    }
    TagLib::FileRef ref(path.c_str(), false);
    if (ref.isNull() || !ref.file()) {
        return false;
    }
    TagLib::PropertyMap props;
    props.insert("TITLE", TagLib::String(std::string(title), TagLib::String::UTF8));
    props.insert("ARTIST", TagLib::String(std::string(artist), TagLib::String::UTF8));
    props.insert("ALBUMARTIST", TagLib::String(std::string(artist), TagLib::String::UTF8));
    props.insert("ALBUM", TagLib::String(std::string(album), TagLib::String::UTF8));
    props.insert("TRACKNUMBER", TagLib::String("1"));
    props.insert("DISCNUMBER", TagLib::String("1"));
    if (!mbid.empty()) {
        props.insert("MUSICBRAINZ_TRACKID", TagLib::String(std::string(mbid), TagLib::String::UTF8));
    }
    return ref.file()->setProperties(props).isEmpty() && ref.file()->save();
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    std::error_code ec;
    std::filesystem::create_directories(profile.data, ec);
    std::filesystem::create_directories(profile.state, ec);
    std::filesystem::create_directories(profile.cache, ec);
    std::filesystem::create_directories(profile.config, ec);
    ::chmod(profile.data.c_str(), 0700);
    ::chmod(profile.state.c_str(), 0700);
    ::chmod(profile.cache.c_str(), 0700);
    ::chmod(profile.config.c_str(), 0700);
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) {
        return false;
    }
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!nt::waitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) {
        return false;
    }
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return nt::waitFor([&] { return stopped; }, 10000);
}

std::string coreDbFile(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    return profile.data + "/generations/" + generation.text() + "/core.sqlite";
}

ScanRoot makeScanRoot(const std::filesystem::path &path)
{
    ScanRoot root;
    root.path = path.string();
    root.name = path.filename().string();
    root.scanEnabled = true;
    root.libraryEnabled = true;
    return root;
}

bool awaitScan(nt::RuntimeFixture &fixture, const std::filesystem::path &root)
{
    bool finished = false;
    bool succeeded = false;
    auto conn = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.background) {
            return;
        }
        finished = true;
        succeeded = outcome.error.empty() && !outcome.canceled;
    });
    fixture.core().scanService()->startScan(root.string());
    if (!nt::waitFor([&] { return finished; }, 20000) || !succeeded) {
        return false;
    }
    return nt::waitFor([&] { return fixture.core().scanService()->idle(); }, 20000);
}

domain::CoreResult<domain::CoreCommandOutcome> submitCoreCommand(nt::RuntimeFixture &fixture, domain::CoreCommand command)
{
    std::optional<domain::CoreResult<domain::CoreCommandOutcome>> out;
    const auto req = fixture.core().m_catalogueOwner->submit(
        fixture.core().m_catalogueOwner->aliveToken(), std::move(command), [&](auto res) { out = std::move(res); }, {});
    if (!req.has_value()) {
        return std::unexpected(req.error());
    }
    if (!nt::waitFor([&] { return out.has_value(); }, 10000)) {
        return std::unexpected(domain::CoreError{domain::CoreErrorCode::Storage, "Timed out"});
    }
    return std::move(*out);
}

std::string sqlText(const std::string &dbPath, const char *sql, std::string_view arg = {})
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(dbPath.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return {};
    }
    const auto closeDb = nt::makeScopeGuard([&] { sqlite3_close(db); });
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        return {};
    }
    const auto fin = nt::makeScopeGuard([&] { sqlite3_finalize(stmt); });
    if (!arg.empty()) {
        sqlite3_bind_text(stmt, 1, arg.data(), static_cast<int>(arg.size()), SQLITE_TRANSIENT);
    }
    if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) == SQLITE_NULL) {
        return {};
    }
    return std::string(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)),
        static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
}

int runTool(const std::string &binary, const std::vector<std::string> &args, std::string &stdOut, std::string &stdErr)
{
    const auto res = nt::runProcess(binary, args, 60000);
    stdOut = res.stdoutData;
    stdErr = res.stderrData;
    if (res.timedOut || res.termSignal != 0 || !res.error.empty()) {
        return -1;
    }
    return res.exitCode;
}

Json parseObj(std::string_view text)
{
    const auto parsed = muzaiten::native::parseJsonObject(text);
    return parsed ? *parsed : Json::object();
}

} // namespace

class CoreAuthorityResolverTest final {
public:
    NT_SUITE(CoreAuthorityResolverTest)
        NT_CASE(replyThatCouldNotBeSavedIsAskedForAgain)
        NT_CASE(musicBrainzFourOutcomesRetryAndEtagCache)
        NT_CASE(interruptedLookupKeepsSavedRecords)
        NT_CASE(picardTaggedMultiCodecUnifiesUnderAuthorityUuidV8AndMahafInterop)
        NT_CASE(optInAcoustIdLookupEmitsCandidateLinksOnly)
        NT_CASE(unreachableServiceEndsABatchSoon)
    NT_END_SUITE()

    void replyThatCouldNotBeSavedIsAskedForAgain();
    void musicBrainzFourOutcomesRetryAndEtagCache();
    void interruptedLookupKeepsSavedRecords();
    void picardTaggedMultiCodecUnifiesUnderAuthorityUuidV8AndMahafInterop();
    void optInAcoustIdLookupEmitsCandidateLinksOnly();
    void unreachableServiceEndsABatchSoon();
};

void CoreAuthorityResolverTest::replyThatCouldNotBeSavedIsAskedForAgain()
{
    MockAuthorityServer server;
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string stem = dir.filePathString(std::string("mb-recording-") + kUuidSame);
    const std::string older = std::string(R"({"id":")") + kUuidSame + R"(","title":"Older Title","length":12000})";
    NT_VERIFY(muzaiten::native::atomicWriteFile(stem + ".json", std::string_view(older)).has_value());
    NT_VERIFY(muzaiten::native::atomicWriteFile(stem + ".etag", std::string_view("\"mb-same-v0\"")).has_value());

    authority::MusicBrainzConfig config;
    config.baseUrl = server.musicBrainzBaseUrl();
    config.cacheDir = dir.pathString();
    config.minIntervalMs = 0;
    authority::AuthorityClient client;

    // The file size limit stands in for a full disk: there is room for the tag and not for the reply.
    struct rlimit limit{};
    NT_COMPARE(::getrlimit(RLIMIT_FSIZE, &limit), 0);
    const auto handler = ::signal(SIGXFSZ, SIG_IGN);
    const struct rlimit small{64, limit.rlim_max};
    NT_COMPARE(::setrlimit(RLIMIT_FSIZE, &small), 0);
    const auto first = client.resolveMusicBrainzRecording(kUuidSame, config);
    const int restored = ::setrlimit(RLIMIT_FSIZE, &limit);
    (void)::signal(SIGXFSZ, handler);
    NT_COMPARE(restored, 0);
    NT_VERIFY(first.metadata.has_value());
    NT_COMPARE(first.metadata->title, std::string("Authority Canonical Song"));

    const auto second = client.resolveMusicBrainzRecording(kUuidSame, config);
    NT_VERIFY(second.metadata.has_value());
    NT_COMPARE(second.metadata->title, std::string("Authority Canonical Song"));
}

void CoreAuthorityResolverTest::musicBrainzFourOutcomesRetryAndEtagCache()
{
    MockAuthorityServer server;
    NT_VERIFY(server.port() > 0);

    const std::string ctlBin = envStr("MUZAITEN_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY required");

    nt::TempDir state;
    NT_VERIFY(state.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());

    const std::string cacheDir = state.filePathString("mb-cache");
    std::string out;
    std::string err;

    // 1. same (200 OK with ETag)
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidSame,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    Json resJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getBool(resJson, "ok"), out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "same"), 1);
    NT_COMPARE(muzaiten::native::getInt(resJson, "from_cache"), 0);
    const auto firstArr = muzaiten::native::getArrayOrEmpty(resJson, "results");
    NT_VERIFY(!firstArr.empty());
    const Json &firstItem = firstArr.front();
    const std::string expectedAuthEntity =
        md::TypeId::forAuthorityRecord(std::string("musicbrainz-recording:") + kUuidSame).format();
    NT_COMPARE(muzaiten::native::getString(firstItem, "requested_entity"), expectedAuthEntity);
    NT_VERIFY(!muzaiten::native::getString(firstItem, "metadata_evidence").empty());

    // After the command, --cache-dir names the lookup cache itself.
    const std::string response = std::string("/mb-recording-") + kUuidSame + ".json";
    NT_VERIFY2(nt::fileExists(cacheDir + response), "lookup response is not in " + cacheDir);

    // Before it, --cache-dir still moves the profile's cache.
    const std::string profileCache = state.filePathString("profile-cache");
    NT_COMPARE(runTool(ctlBin, {"--cache-dir", profileCache, "--json", "authority", "resolve",
        "--mbid", kUuidSame,
        "--base-url", server.musicBrainzBaseUrl(), "--min-interval-ms", "0"}, out, err), 0);
    NT_VERIFY2(nt::fileExists(profileCache + "/authority" + response), "profile cache is unused");

    // A missing directory never takes the next option, and one lookup has one cache.
    for (const std::vector<std::string> &wrong : std::vector<std::vector<std::string>>{
             {"--cache-dir", "--no-apply-bindings"}, {"--cache-dir", ""},
             {"--cache-dir", cacheDir, "--cache-dir=" + profileCache}}) {
        std::vector<std::string> call{"--json", "authority", "resolve", "--mbid", kUuidSame,
            "--base-url", server.musicBrainzBaseUrl(), "--min-interval-ms", "0"};
        call.insert(call.end(), wrong.begin(), wrong.end());
        NT_VERIFY(runTool(ctlBin, call, out, err) != 0);
    }

    // 2. second call hits 304 Not Modified via ETag cache.
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidSame,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    resJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "same"), 1);
    NT_COMPARE(muzaiten::native::getInt(resJson, "from_cache"), 1);
    NT_COMPARE(server.etagNotModifiedHits(), 1);

    // 3. redirect (old MBID -> merged new MBID with retractable same-as link)
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidRedirectOld,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    resJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "redirect"), 1);
    const auto redirArr = muzaiten::native::getArrayOrEmpty(resJson, "results");
    NT_VERIFY(!redirArr.empty());
    NT_VERIFY(!muzaiten::native::getString(redirArr.front(), "redirect_link").empty());
    const std::string oldEntity = md::TypeId::forAuthorityRecord(std::string("musicbrainz-recording:") + kUuidRedirectOld).format();
    const std::string newEntity = md::TypeId::forAuthorityRecord(std::string("musicbrainz-recording:") + kUuidRedirectNew).format();
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto gOld = store->canonical(domain::AliasRelation::SameAs, oldEntity);
        const auto gNew = store->canonical(domain::AliasRelation::SameAs, newEntity);
        NT_VERIFY(gOld.has_value() && gNew.has_value());
        NT_COMPARE(gOld->canonical, gNew->canonical);
        NT_COMPARE(gOld->members.size(), std::size_t{2});
    }

    // 4. 429 Too Many Requests with Retry-After -> automatic backoff & recovery
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidRateLimited,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    resJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "same"), 1);
    NT_COMPARE(server.rateLimitHits(), 2);
    const auto rlArr = muzaiten::native::getArrayOrEmpty(resJson, "results");
    NT_VERIFY(!rlArr.empty());
    NT_COMPARE(muzaiten::native::getInt(rlArr.front(), "retries"), 1);

    // A pause longer than a lookup waits for -> no request before its time.
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidLongWait, "--no-apply-bindings",
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    NT_COMPARE(server.longWaitHits(), 1);

    // A connection closed without a response -> another attempt.
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidDropped,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    resJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getInt(resJson, "same") == 1, out);
    NT_COMPARE(server.droppedHits(), 2);

    // 5. 404 -> not-found (no resolved, no identified-by link)
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidNotFound,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    resJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "not_found"), 1);
    const auto nfArr = muzaiten::native::getArrayOrEmpty(resJson, "results");
    NT_VERIFY(!nfArr.empty());
    NT_VERIFY(muzaiten::native::getString(nfArr.front(), "link").empty());

    // 6. 503 -> unavailable after retries
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidUnavailable,
        "--base-url", server.musicBrainzBaseUrl(),
        "--cache-dir", cacheDir, "--min-interval-ms", "0"}, out, err), 0);
    resJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "unavailable"), 1);

    // Verify authority status counts all four outcomes accurately.
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "status"}, out, err), 0);
    const Json statusJson = parseObj(out);
    NT_VERIFY(muzaiten::native::getBool(statusJson, "ok"));
    NT_VERIFY(muzaiten::native::getInt(statusJson, "resolved_same") >= 4); // kUuidSame, kUuidRedirectNew, kUuidRateLimited, kUuidDropped
    NT_COMPARE(muzaiten::native::getInt(statusJson, "resolved_redirect"), 1);
    NT_COMPARE(muzaiten::native::getInt(statusJson, "resolved_not_found"), 1);
    NT_COMPARE(muzaiten::native::getInt(statusJson, "resolved_unavailable"), 2); // kUuidUnavailable, kUuidLongWait
}

void CoreAuthorityResolverTest::interruptedLookupKeepsSavedRecords()
{
    MockAuthorityServer server;
    NT_VERIFY(server.port() > 0);
    const std::string ctlBin = envStr("MUZAITEN_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY required");

    nt::TempDir state;
    NT_VERIFY(state.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");
    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);

    // The pause before the second request outlasts the command.
    const auto stopped = nt::runProcess(ctlBin, {"--json", "authority", "resolve",
        "--mbid", kUuidSame, "--mbid", kUuidRateLimited,
        "--base-url", server.musicBrainzBaseUrl(), "--min-interval-ms", "60000"}, 5000);
    NT_VERIFY(stopped.timedOut);
    NT_COMPARE(server.rateLimitHits(), 0);

    std::string out;
    std::string err;
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "status"}, out, err), 0);
    NT_VERIFY2(muzaiten::native::getInt(parseObj(out), "resolved_same") == 1, out);
}

void CoreAuthorityResolverTest::picardTaggedMultiCodecUnifiesUnderAuthorityUuidV8AndMahafInterop()
{
    MockAuthorityServer server;
    NT_VERIFY(server.port() > 0);

    const std::string ctlBin = envStr("MUZAITEN_BINARY");
    const std::string conformBin = envStr("MDM_CONFORM_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY required");
    NT_VERIFY2(!conformBin.empty() && nt::fileExists(conformBin), "MDM_CONFORM_BINARY required");

    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto flacPath = root / "AlbumA" / "canonical.flac";
    const auto mp3Path = root / "AlbumB" / "canonical.mp3";
    NT_VERIFY(renderAudio(flacPath, {"-c:a", "flac"},
        "Authority Canonical Song", "Authority Artist", "FLAC Pressing", kUuidSame));
    NT_VERIFY(renderAudio(mp3Path, {"-c:a", "libmp3lame", "-b:a", "192k"},
        "Authority Canonical Song", "Authority Artist", "MP3 Pressing", kUuidSame));

    std::string recFlac;
    std::string recMp3;
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        NT_VERIFY(awaitScan(fixture, root));

        recFlac = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "AlbumA/canonical.flac");
        recMp3 = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "AlbumB/canonical.mp3");
        NT_VERIFY(!recFlac.empty() && !recMp3.empty() && recFlac != recMp3);
        NT_VERIFY(fixture.shutdown());
    }

    std::string out;
    std::string err;
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "status"}, out, err), 0);
    NT_COMPARE(muzaiten::native::getInt(parseObj(out), "pending_recording_mbids"), 1);

    // The answer is saved while its files are not linked yet, as after an interrupted run.
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve", "--pending", "--no-apply-bindings",
        "--base-url", server.musicBrainzBaseUrl(), "--min-interval-ms", "0"}, out, err), 0);
    NT_COMPARE(muzaiten::native::getInt(parseObj(out), "same"), 1);
    NT_COMPARE(muzaiten::native::getInt(parseObj(out), "binding_additions"), 0);

    // The next pending run has nothing to look up. Its bindings unify both local files through
    // recording-mbid-bucket/1 directly under deterministic UUIDv8
    // TypeId::forAuthorityRecord("musicbrainz-recording:" + kUuidSame).
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "resolve", "--pending",
        "--base-url", server.musicBrainzBaseUrl(), "--min-interval-ms", "0"}, out, err), 0);
    const Json resJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getBool(resJson, "ok"), out);
    NT_COMPARE(muzaiten::native::getInt(resJson, "requested_count"), 0);
    NT_VERIFY2(muzaiten::native::getInt(resJson, "binding_additions") >= 2, out);

    const std::string authorityEntity = md::TypeId::forAuthorityRecord(
        std::string("musicbrainz-recording:") + kUuidSame).format();
    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto groupA = store->canonical(domain::AliasRelation::SameAs, recFlac);
        const auto groupB = store->canonical(domain::AliasRelation::SameAs, recMp3);
        const auto groupAuth = store->canonical(domain::AliasRelation::SameAs, authorityEntity);
        NT_VERIFY(groupA.has_value() && groupB.has_value() && groupAuth.has_value());
        NT_COMPARE(groupA->canonical, groupB->canonical);
        NT_COMPARE(groupA->canonical, groupAuth->canonical);
        NT_COMPARE(groupA->members.size(), std::size_t{3}); // recFlac + recMp3 + authorityEntity

        // Both files remain distinct playable sources under the unified recording.
        const auto sources = store->recordingSources(authorityEntity);
        NT_VERIFY(sources.has_value() && sources->size() == 2);

        // Catalogue metadata (title + ISRC) was admitted on the authority recording.
        const auto catEv = store->evidenceFor(authorityEntity, "catalogue-metadata/1", 10);
        NT_VERIFY(catEv.has_value() && !catEv->empty());
    }

    // Create a playlist referencing the authority UUIDv8 recording and rate one copy -> propagates to all 3.
    std::string playlistId;
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const auto install = store->installation();
        NT_VERIFY(install.has_value());

        domain::EditAnnotation edit;
        edit.listener = install->listener;
        edit.subject = recFlac;
        edit.at = currentEpochMs();
        edit.value = domain::RatingEdit{80};
        const auto rated = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("edit").format(), std::move(edit), std::nullopt});
        NT_VERIFY(rated.has_value());

        const auto fresh = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(fresh.has_value());
        const std::array<std::string, 3> subjects{recFlac, recMp3, authorityEntity};
        const auto views = fresh->personalViews(install->listener, subjects);
        NT_VERIFY(views.has_value() && views->size() == 3);
        for (const auto &view : *views) {
            NT_COMPARE(view.active.score, std::optional<int>(80));
        }

        md::Value occ = md::object();
        md::setMember(occ, "status", md::stringValue("resolved"));
        md::setMember(occ, "recording", md::stringValue(authorityEntity));
        md::Value disp = md::object();
        md::setMember(disp, "title", md::stringValue("Authority Canonical Song"));
        md::setMember(disp, "artist", md::stringValue("Authority Artist"));
        md::setMember(occ, "display", std::move(disp));

        domain::CreatePlaylist create;
        create.name = "Authority Interop Playlist";
        create.occurrences.push_back(domain::PlaylistOccurrenceInput{md::encodeRecord(occ)});
        const auto created = submitCoreCommand(fixture,
            domain::CoreCommand{md::TypeId::mint("cmd").format(), domain::PlaylistCommand{std::move(create)}, std::nullopt});
        NT_VERIFY(created.has_value() && created->playlistId.has_value());
        playlistId = *created->playlistId;
        NT_VERIFY(fixture.shutdown());
    }

    // Export .mzt and validate with mdm-conform --profile muzaiten.
    const std::string mztPath = state.filePathString("authority-interop.mzt");
    NT_COMPARE(runTool(ctlBin, {"--json", "export", "playlist", playlistId, mztPath}, out, err), 0);
    NT_COMPARE(runTool(conformBin, {"--profile", "muzaiten", mztPath}, out, err), 0);
    const Json confJson = parseObj(out);
    NT_COMPARE(muzaiten::native::getString(confJson, "format"), std::string("mzt"));
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(confJson, "diagnostics").size(), std::size_t{0});

    // Cross-implementation lab verification: if `mahaf` is installed locally, import the
    // exported .mzt into an isolated Mahaf store and verify Mahaf holds the exact same
    // deterministic UUIDv8 authority recording ID and authority-resolution/1 evidence!
    std::string mahafBin;
    if (const auto found = nt::findExecutable("mahaf")) {
        mahafBin = found->string();
    } else if (const std::string home = envStr("HOME"); !home.empty()) {
        const auto cabalMahaf = std::filesystem::path(home) / ".local/share/cabal/bin/mahaf";
        if (nt::fileExists(cabalMahaf)) {
            mahafBin = cabalMahaf.string();
        }
    }
    if (!mahafBin.empty()) {
        const std::string mahafState = state.filePathString("mahaf-state");
        const std::string mahafStore = state.filePathString("mahaf-store");
        NT_VERIFY(state.mkpath("mahaf-state"));
        const int impRc = runTool(mahafBin, {"--state-root", mahafState,
            "import", "--format", "mzt", mahafStore, mztPath}, out, err);
        if (impRc != 0 && (out.find("DRAFT-MISMATCH") != std::string::npos || err.find("DRAFT-MISMATCH") != std::string::npos)) {
            const std::string msg = trimAscii(err.empty() ? out : err);
            std::fprintf(stderr, "Skipping optional external mahaf cross-check: installed mahaf rejected Draft 6 with DRAFT-MISMATCH (%s)\n",
                msg.c_str());
        } else {
            NT_VERIFY2(impRc == 0, "mahaf import failed: out=" + out + " err=" + err);

            const int recRc = runTool(mahafBin, {"--state-root", mahafState, "recordings", mahafStore}, out, err);
            NT_VERIFY2(recRc == 0, "mahaf recordings failed: out=" + out + " err=" + err);
            NT_VERIFY2(out.find(authorityEntity) != std::string::npos,
                "Mahaf recordings output missing deterministic authority UUIDv8: " + out);
        }
    }
}

void CoreAuthorityResolverTest::optInAcoustIdLookupEmitsCandidateLinksOnly()
{
    MockAuthorityServer server;
    NT_VERIFY(server.port() > 0);

    const std::string ctlBin = envStr("MUZAITEN_BINARY");
    NT_VERIFY2(!ctlBin.empty() && nt::fileExists(ctlBin), "MUZAITEN_BINARY required");

    nt::TempDir state;
    nt::TempDir media;
    NT_VERIFY(state.isValid() && media.isValid());
    nt::ScopedEnv rootEnv("MUZAITEN_STATE_ROOT", state.pathString());
    auto genEnv = nt::ScopedEnv::unset("MUZAITEN_STORE_GENERATION");
    auto keyEnv = nt::ScopedEnv::unset("MUZAITEN_ACOUSTID_API_KEY");

    const auto generation = domain::GenerationId::mint();
    const auto stores = StoreGeneration::select();
    NT_VERIFY(initializePair(stores.profile(), generation));
    ::setenv("MUZAITEN_STORE_GENERATION", generation.text().c_str(), 1);
    const auto pair = domain::HistoryPath::checked(stores.profile(), generation);
    NT_VERIFY(pair.has_value());
    const std::string coreDb = coreDbFile(stores.profile(), generation);

    const auto root = media.filePath("Music");
    const auto flacPath = root / "Untagged" / "mystery.flac";
    NT_VERIFY(renderAudio(flacPath, {"-c:a", "flac"},
        "Mystery Track", "Unknown Performer", "Demo Tape"));

    std::string recId;
    {
        nt::RuntimeFixture fixture;
        NT_VERIFY(fixture.start({}, 10000, &generation));
        NT_VERIFY(fixture.core().database()->saveScanRoot(makeScanRoot(root)));
        NT_VERIFY(awaitScan(fixture, root));
        recId = sqlText(coreDb, R"(SELECT c.recording FROM ops_file_capture c
            JOIN ops_file_placement p ON p.file_rid=c.file_rid WHERE p.relative_path=?1)", "Untagged/mystery.flac");
        NT_VERIFY(!recId.empty());
        NT_VERIFY(fixture.shutdown());
    }

    std::string out;
    std::string err;
    NT_COMPARE(runTool(ctlBin, {"--json", "identity", "fingerprint", "--all"}, out, err), 0);

    // Without API key, lookup-acoustid refuses cleanly (opt-in only).
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "lookup-acoustid", "--pending",
        "--base-url", server.acoustIdUrl(), "--min-interval-ms", "0"}, out, err), 1);

    // With explicit API key, emits strictly candidate identified-by links (never accepted).
    NT_COMPARE(runTool(ctlBin, {"--json", "authority", "lookup-acoustid", "--pending",
        "--api-key", "test-key", "--base-url", server.acoustIdUrl(),
        "--min-interval-ms", "0"}, out, err), 0);
    const Json lookupJson = parseObj(out);
    NT_VERIFY2(muzaiten::native::getBool(lookupJson, "ok"), out);
    NT_COMPARE(server.acoustIdHits(), 3);
    NT_COMPARE(muzaiten::native::getInt(lookupJson, "looked_up"), 1);
    NT_COMPARE(muzaiten::native::getInt(lookupJson, "candidate_links_added"), 2);

    {
        const auto store = domain::CoreStore::open(pair->corePath());
        NT_VERIFY(store.has_value());
        const std::string acoustKey = std::string("acoustid/track:") + kAcoustIdTrack;
        const std::string mbidKey = std::string("musicbrainz-recording:") + kUuidSame;
        const auto acoustHeads = store->linkHeads(
            domain::LinkKey{recId, "identified-by", domain::LiteralTarget{acoustKey}});
        const auto mbidHeads = store->linkHeads(
            domain::LinkKey{recId, "identified-by", domain::LiteralTarget{mbidKey}});
        NT_VERIFY(acoustHeads.has_value() && mbidHeads.has_value());
        NT_COMPARE(acoustHeads->state, domain::LinkState::Candidate);
        NT_COMPARE(mbidHeads->state, domain::LinkState::Candidate);

        // Candidate AcoustID links do NOT auto-merge or auto-accept recordings.
        const auto status = store->authorityStatus();
        NT_VERIFY(status.has_value());
        NT_COMPARE(status->candidateAcoustIdLinks, std::size_t{2});
    }
}

void CoreAuthorityResolverTest::unreachableServiceEndsABatchSoon()
{
    std::uint16_t closedPort = 0;
    {
        nt::TestTcpServer server;
        NT_VERIFY(server.listen(0));
        closedPort = server.serverPort();
    }
    authority::MusicBrainzConfig config;
    config.baseUrl = "http://127.0.0.1:" + std::to_string(closedPort) + "/ws/2";
    config.minIntervalMs = 0;
    config.maxRetries = 1;
    authority::AuthorityClient client;
    const auto first = client.resolveMusicBrainzRecording(kUuidSame, config);
    NT_COMPARE(first.outcome, std::string("unavailable"));
    NT_COMPARE(first.retries, 1);
    // The rest of a batch does not repeat the wait for a service that is out of reach.
    const auto second = client.resolveMusicBrainzRecording(kUuidNotFound, config);
    NT_COMPARE(second.outcome, std::string("unavailable"));
    NT_COMPARE(second.retries, 0);
}

NT_MAIN(CoreAuthorityResolverTest)
