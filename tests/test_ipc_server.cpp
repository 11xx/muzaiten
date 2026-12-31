#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "ipc/RuntimeIpcClient.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

using muzaiten::native::Json;

bool localSocketBindBlocked(const std::string &path)
{
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return errno == EPERM;
    }

    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
        ::close(fd);
        return false;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    const bool blocked =
        ::bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 && errno == EPERM;
    ::close(fd);
    ::unlink(path.c_str());
    return blocked;
}

std::int64_t threadCpuMs()
{
    timespec used{};
    ::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &used);
    return static_cast<std::int64_t>(used.tv_sec) * 1000 + used.tv_nsec / 1'000'000;
}

std::size_t countChar(std::string_view sv, char c)
{
    return static_cast<std::size_t>(std::count(sv.begin(), sv.end(), c));
}

std::vector<std::string> splitByNewline(std::string_view sv)
{
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (pos <= sv.size()) {
        const std::size_t nl = sv.find('\n', pos);
        if (nl == std::string_view::npos) {
            out.emplace_back(sv.substr(pos));
            break;
        }
        out.emplace_back(sv.substr(pos, nl - pos));
        pos = nl + 1;
    }
    return out;
}

Json parseObj(std::string_view sv)
{
    const auto parsed = muzaiten::native::parseJsonObject(sv);
    return parsed ? *parsed : Json::object();
}

std::string sha1Hex(std::string_view input)
{
    std::uint32_t h0 = 0x67452301u;
    std::uint32_t h1 = 0xEFCDAB89u;
    std::uint32_t h2 = 0x98BADCFEu;
    std::uint32_t h3 = 0x10325476u;
    std::uint32_t h4 = 0xC3D2E1F0u;

    const auto processBlock = [&](const std::uint8_t block[64]) noexcept {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24u)
                | (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16u)
                | (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8u)
                | static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        std::uint32_t a = h0;
        std::uint32_t b = h1;
        std::uint32_t c = h2;
        std::uint32_t d = h3;
        std::uint32_t e = h4;
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f = 0;
            std::uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const std::uint32_t temp = std::rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    };

    const auto *bytes = reinterpret_cast<const std::uint8_t *>(input.data());
    const std::size_t len = input.size();
    std::size_t pos = 0;
    while (pos + 64 <= len) {
        processBlock(bytes + pos);
        pos += 64;
    }

    std::uint8_t tail[128]{};
    const std::size_t rem = len - pos;
    if (rem > 0) {
        std::memcpy(tail, bytes + pos, rem);
    }
    tail[rem] = 0x80u;
    const std::size_t totalTail = (rem + 9 <= 64) ? 64 : 128;
    const std::uint64_t bitLen = static_cast<std::uint64_t>(len) * 8u;
    for (int i = 0; i < 8; ++i) {
        tail[totalTail - 1 - static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((bitLen >> (i * 8)) & 0xFFu);
    }
    processBlock(tail);
    if (totalTail == 128) {
        processBlock(tail + 64);
    }

    char out[41];
    std::snprintf(out, sizeof(out), "%08x%08x%08x%08x%08x", h0, h1, h2, h3, h4);
    return std::string(out, 40);
}

} // namespace

// Exercises the IPC transport: framing, dispatch to the handler, the ok/error
// reply envelope, and malformed input. The runtime command semantics
// are not under test here: the handler is a stub.
class IpcServerTest final {
public:
    NT_SUITE(IpcServerTest)
        NT_CASE(repliesToHandlerResult)
        NT_CASE(wrapsHandlerErrors)
        NT_CASE(rejectsMalformedRequests)
        NT_CASE(handlesMultipleRequestsPerConnection)
        NT_CASE(waitsForFileDescriptorsWithoutSpinning)
        NT_CASE(secondServerCannotStealLiveSocket)
        NT_CASE(recoversFreshDeadPidLockFile)
        NT_CASE(refusesLockFileHeldByLiveOwner)
        NT_CASE(recoversUnheldLockFileAtOnce)
        NT_CASE(refusesConnectionsBeyondClientLimit)
        NT_CASE(rejectsOversizedCompleteRequest)
        NT_CASE(deferredReplyKeepsRequestOrder)
        NT_CASE(deferredReplyNotifiesOnClientDisconnect)
        NT_CASE(deferredReplyReachesClientThatClosedItsSendingSide)
        NT_CASE(multiplexedRequestsBypassHeadOfLineBlockingAndPreserveFifo)
        NT_CASE(headOfLineLargeReplySucceedsWhileOutOfOrderAndBackloggedEvict)
        NT_CASE(refusedDeferReplyReturnsEmptyCallable)
        NT_CASE(bulkArtworkDeferCapReservesInteractiveSlots)
        NT_CASE(profileLockCoordinatesWithRuntimeListener)
        NT_CASE(desktopRemoteLockCoexistsWithProfileLockAndBlocksSecondDesktop)
        NT_CASE(socketPathsHandleShortLongAndOverlongCleanly)
        NT_CASE(argsTierDoesNotCollideWithEnvelopeTierAndHashesDistinctly)
        NT_CASE(unsetXdgRuntimeDirUsesPrivateFallbackDirectory)
        NT_CASE(updateWatchRearmsAfterDisableBoth)
    NT_END_SUITE()

    void init();
    void cleanup();
    void repliesToHandlerResult();
    void wrapsHandlerErrors();
    void rejectsMalformedRequests();
    void handlesMultipleRequestsPerConnection();
    void waitsForFileDescriptorsWithoutSpinning();
    void secondServerCannotStealLiveSocket();
    void recoversFreshDeadPidLockFile();
    void refusesLockFileHeldByLiveOwner();
    void recoversUnheldLockFileAtOnce();
    void refusesConnectionsBeyondClientLimit();
    void rejectsOversizedCompleteRequest();
    void deferredReplyKeepsRequestOrder();
    void deferredReplyNotifiesOnClientDisconnect();
    void deferredReplyReachesClientThatClosedItsSendingSide();
    void multiplexedRequestsBypassHeadOfLineBlockingAndPreserveFifo();
    void headOfLineLargeReplySucceedsWhileOutOfOrderAndBackloggedEvict();
    void refusedDeferReplyReturnsEmptyCallable();
    void bulkArtworkDeferCapReservesInteractiveSlots();
    void profileLockCoordinatesWithRuntimeListener();
    void desktopRemoteLockCoexistsWithProfileLockAndBlocksSecondDesktop();
    void socketPathsHandleShortLongAndOverlongCleanly();
    void argsTierDoesNotCollideWithEnvelopeTierAndHashesDistinctly();
    void unsetXdgRuntimeDirUsesPrivateFallbackDirectory();
    void updateWatchRearmsAfterDisableBoth();

private:
    Json roundTrip(std::string_view line);

    nt::TempDir m_dir;
    IpcServer *m_server = nullptr;
    std::string m_path;
    IpcServer::Reply m_deferred;
};

void IpcServerTest::init()
{
    m_server = new IpcServer();
    m_path = m_dir.filePathString("ipc.sock");
    m_deferred = {};
    m_server->setHandler([this](const std::string &command, const Json &args) -> Json {
        if (command == "echo") {
            return Json{{"echoed", args}};
        }
        if (command == "later") {
            m_deferred = m_server->deferReply();
            return Json{{"answered", "too early"}};
        }
        return Json{{"error", "unknown command \"" + command + "\""}};
    });
    if (!m_server->listen(m_path)) {
        if (localSocketBindBlocked(m_dir.filePathString("probe.sock"))) {
            NT_SKIP("local socket binding is blocked by this sandbox");
        }
        NT_VERIFY2(false, m_server->lastError());
    }
}

void IpcServerTest::cleanup()
{
    delete m_server;
    m_server = nullptr;
}

Json IpcServerTest::roundTrip(std::string_view line)
{
    // Server and client share this thread, so pump the event loop (nt::waitFor)
    // instead of blocking without pumping, which would starve the server side.
    nt::TestSocket socket;
    socket.connectToServer(m_path);
    if (!nt::waitFor([&] { return socket.isConnected(); }, 2000)) {
        return Json::object();
    }
    std::string wire(line);
    wire.push_back('\n');
    socket.write(wire);
    std::string reply;
    if (!nt::waitFor([&] {
            reply += socket.readAll();
            return reply.find('\n') != std::string::npos;
        }, 2000)) {
        return Json::object();
    }
    return parseObj(reply.substr(0, reply.find('\n')));
}

void IpcServerTest::rejectsOversizedCompleteRequest()
{
    const std::string request = std::string("{\"command\":\"echo\",\"args\":{\"value\":\"")
        + std::string(70 * 1024, 'x') + "\"}}";
    const auto reply = roundTrip(request);
    NT_COMPARE(muzaiten::native::getString(reply, "error"), std::string("request too large"));
}

void IpcServerTest::repliesToHandlerResult()
{
    const Json reply = roundTrip(R"({"command":"echo","args":{"value":42}})");
    NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(reply, "echoed"), "value"), 42);
}

void IpcServerTest::wrapsHandlerErrors()
{
    const Json reply = roundTrip(R"({"command":"nope"})");
    NT_VERIFY(!muzaiten::native::getBool(reply, "ok"));
    NT_COMPARE(muzaiten::native::getString(reply, "error"), std::string("unknown command \"nope\""));
}

void IpcServerTest::rejectsMalformedRequests()
{
    NT_VERIFY(!muzaiten::native::getBool(roundTrip("this is not json"), "ok"));
    NT_VERIFY(!muzaiten::native::getBool(roundTrip("[1,2,3]"), "ok"));
    NT_VERIFY(!muzaiten::native::getBool(roundTrip(R"({"args":{}})"), "ok"));
}

void IpcServerTest::handlesMultipleRequestsPerConnection()
{
    nt::TestSocket socket;
    socket.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
    // Two requests in one write: framing must split them into two replies.
    socket.write(R"({"command":"echo","args":{"n":1}})" "\n" R"({"command":"echo","args":{"n":2}})" "\n");
    std::string data;
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 2;
    }, 2000));
    const auto lines = splitByNewline(data);
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(parseObj(lines[0]), "echoed"), "n"), 1);
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(parseObj(lines[1]), "echoed"), "n"), 2);
}

void IpcServerTest::waitsForFileDescriptorsWithoutSpinning()
{
    nt::TestSocket waiting;
    waiting.connectToServer(m_path);
    waiting.write(R"({"command":"echo","args":{"n":7}})" "\n");

    // Nothing can be opened from here on, so the pending connection stays queued.
    rlimit before{};
    NT_COMPARE(::getrlimit(RLIMIT_NOFILE, &before), 0);
    rlimit exhausted = before;
    exhausted.rlim_cur = 0;
    NT_COMPARE(::setrlimit(RLIMIT_NOFILE, &exhausted), 0);
    const std::int64_t cpuBefore = threadCpuMs();
    (void)nt::waitFor([] { return false; }, 600);
    const std::int64_t cpuUsed = threadCpuMs() - cpuBefore;
    NT_COMPARE(::setrlimit(RLIMIT_NOFILE, &before), 0);
    NT_COMPARE(m_server->connectedClientCount(), 0);
    NT_VERIFY2(cpuUsed < 200, "used " + std::to_string(cpuUsed) + " ms of processor time in 600 ms");

    NT_VERIFY(nt::waitFor([&] { return waiting.canReadLine(); }, 2000));
    NT_VERIFY(muzaiten::native::getBool(parseObj(waiting.readLine()), "ok"));
}

void IpcServerTest::secondServerCannotStealLiveSocket()
{
    IpcServer second;
    NT_VERIFY(!second.listen(m_path));
    NT_VERIFY(!second.lastError().empty());

    const Json reply = roundTrip(R"({"command":"echo","args":{"still":true}})");
    NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
    NT_COMPARE(muzaiten::native::getBool(muzaiten::native::getObjectOrEmpty(reply, "echoed"), "still"), true);
}

void IpcServerTest::recoversFreshDeadPidLockFile()
{
    const std::string path = m_dir.filePathString("dead-pid.sock");
    const std::string lockPath = path + ".lock";
    std::string templateLock;
    {
        muzaiten::native::LockFile seed(lockPath);
        NT_VERIFY(seed.tryLock());
        const auto content = nt::readFile(lockPath);
        NT_VERIFY(content.has_value());
        templateLock = *content;
        seed.unlock();
    }
    const std::size_t firstNewline = templateLock.find('\n');
    NT_VERIFY(firstNewline != std::string::npos && firstNewline > 0);

    const auto childRes = nt::runProcess("/bin/sh", {"-c", "echo $$"}, 5000);
    NT_VERIFY(childRes.ok());
    const std::int64_t deadPid = std::strtoll(childRes.stdoutData.c_str(), nullptr, 10);
    NT_VERIFY(deadPid > 0);

    const std::string payload = std::to_string(deadPid) + templateLock.substr(firstNewline);
    NT_VERIFY(nt::writeFile(lockPath, payload));

    IpcServer recovered;
    NT_VERIFY2(recovered.listen(path), recovered.lastError());
}

// A release that goes by the record holds the same kernel lock on the file.
void IpcServerTest::refusesLockFileHeldByLiveOwner()
{
    const std::string path = m_dir.filePathString("live-owner.sock");
    const std::string lockPath = path + ".lock";
    muzaiten::native::LockFile owner(lockPath);
    NT_VERIFY(owner.tryLock());
    const auto record = nt::readFile(lockPath);
    NT_VERIFY(record.has_value() && !record->empty());

    // Even a record that is missing or old does not weaken a held lock.
    for (const std::string &written : {*record, std::string()}) {
        NT_VERIFY(nt::writeFile(lockPath, written));
        const std::time_t agedSeconds = std::time(nullptr) - 300;
        const timespec times[2]{{agedSeconds, 0}, {agedSeconds, 0}};
        NT_COMPARE(::utimensat(AT_FDCWD, lockPath.c_str(), times, 0), 0);
        IpcServer contender;
        NT_VERIFY(!contender.listen(path));
        NT_VERIFY(contender.lastError().contains(lockPath));
    }
    owner.unlock();
    IpcServer next;
    NT_VERIFY2(next.listen(path), next.lastError());
    // The other way round, the record keeps a release that goes by it away.
    muzaiten::native::LockFile older(lockPath);
    NT_VERIFY(!older.tryLock());
}

// A player killed before it wrote its record leaves an empty or partial file,
// and its number can belong to another process by now. Nobody holds either.
void IpcServerTest::recoversUnheldLockFileAtOnce()
{
    const std::string path = m_dir.filePathString("unheld.sock");
    const std::string lockPath = path + ".lock";
    std::string record;
    {
        muzaiten::native::LockFile seed(lockPath);
        NT_VERIFY(seed.tryLock());
        record = nt::readFile(lockPath).value_or(std::string());
    }
    NT_VERIFY(record.starts_with(std::to_string(::getpid()) + "\n"));
    for (const std::string &left : {std::string(), record.substr(0, 3), record}) {
        NT_VERIFY(nt::writeFile(lockPath, left));
        IpcServer recovered;
        NT_VERIFY2(recovered.listen(path), recovered.lastError());
        NT_COMPARE(nt::readFile(lockPath).value_or(std::string()), record);
    }
}

void IpcServerTest::refusesConnectionsBeyondClientLimit()
{
    IpcServer::ClientLimits limits = m_server->limits();
    limits.maxClients = 2;
    m_server->setLimits(limits);

    nt::TestSocket first;
    first.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return m_server->connectedClientCount() == 1; }, 2000));
    {
        nt::TestSocket second;
        second.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return m_server->connectedClientCount() == 2; }, 2000));

        nt::TestSocket refused;
        refused.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return refused.canReadLine(); }, 2000));
        const Json reply = parseObj(refused.readLine());
        NT_VERIFY(!muzaiten::native::getBool(reply, "ok"));
        NT_COMPARE(muzaiten::native::getString(reply, "code"), std::string("too-many-clients"));
        NT_VERIFY(nt::waitFor([&] { return !refused.isConnected(); }, 2000));
        NT_COMPARE(m_server->connectedClientCount(), 2);
        second.abort();
    }

    // A connection that ends makes room for the next one.
    NT_VERIFY(nt::waitFor([&] { return m_server->connectedClientCount() == 1; }, 2000));
    const Json reply = roundTrip(R"({"command":"echo","args":{"n":1}})");
    NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
}

// Claim: a handler that defers its reply answers the request through the
// Reply it was given, and the replies to later requests on that connection
// wait for it. Rejects a server that sends the handler's own return value, or
// writes a later request's reply ahead of the deferred one.
void IpcServerTest::deferredReplyKeepsRequestOrder()
{
    NT_VERIFY(!m_server->deferReply());
    nt::TestSocket socket;
    socket.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
    socket.write(R"({"command":"later"})" "\n" R"({"command":"echo","args":{"n":2}})" "\n");
    NT_VERIFY(nt::waitFor([&] { return static_cast<bool>(m_deferred); }, 2000));
    std::string data;
    NT_WAIT(100);
    data += socket.readAll();
    NT_VERIFY2(data.empty(), data);

    m_deferred(Json{{"answered", "later"}});
    m_deferred(Json{{"answered", "twice"}});
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 2;
    }, 2000));
    const auto lines = splitByNewline(data);
    NT_COMPARE(lines.size(), std::size_t{3});
    NT_COMPARE(muzaiten::native::getString(parseObj(lines[0]), "answered"), std::string("later"));
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(parseObj(lines[1]), "echoed"), "n"), 2);
}

void IpcServerTest::deferredReplyNotifiesOnClientDisconnect()
{
    int disconnects = 0;
    std::uint64_t requester = 0;
    IpcServer::Reply deferred;
    m_server->setHandler([&](const std::string &command, const Json &) -> Json {
        if (command == "later") {
            requester = m_server->requester();
            deferred = m_server->deferReply([&disconnects]() { ++disconnects; });
            return Json::object();
        }
        return Json::object();
    });

    // Disconnect before answering fires onDisconnect and immediately marks the
    // requester disconnected before the event loop processes disconnected().
    {
        nt::TestSocket socket;
        socket.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
        socket.write(R"({"command":"later"})" "\n");
        NT_VERIFY(nt::waitFor([&] { return static_cast<bool>(deferred); }, 2000));
        NT_VERIFY(m_server->isRequesterConnected(requester));

        socket.abort();
        NT_VERIFY(!m_server->isRequesterConnected(requester));
        NT_VERIFY(nt::waitFor([&] { return disconnects == 1; }, 2000));
    }

    // Answering before disconnect disarms onDisconnect.
    disconnects = 0;
    deferred = {};
    requester = 0;
    {
        nt::TestSocket socket;
        socket.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
        socket.write(R"({"command":"later"})" "\n");
        NT_VERIFY(nt::waitFor([&] { return static_cast<bool>(deferred); }, 2000));
        NT_VERIFY(m_server->isRequesterConnected(requester));

        deferred(Json{{"answered", "now"}});
        std::string reply;
        NT_VERIFY(nt::waitFor([&] {
            reply += socket.readAll();
            return reply.find('\n') != std::string::npos;
        }, 2000));
        NT_VERIFY(muzaiten::native::getBool(parseObj(reply.substr(0, reply.find('\n'))), "ok"));

        socket.disconnectFromServer();
        NT_WAIT(50);
        NT_COMPARE(disconnects, 0);
    }
}

void IpcServerTest::deferredReplyReachesClientThatClosedItsSendingSide()
{
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    NT_VERIFY(fd >= 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    NT_VERIFY(m_path.size() < sizeof(address.sun_path));
    std::memcpy(address.sun_path, m_path.c_str(), m_path.size() + 1);
    NT_COMPARE(::connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)), 0);
    nt::TestSocket socket;
    socket.adoptFd(fd);

    // What `printf ... | socat - UNIX-CONNECT:...` does.
    socket.write(R"({"command":"later"})" "\n" R"({"command":"echo","args":{"n":2}})" "\n");
    socket.flush();
    NT_COMPARE(::shutdown(fd, SHUT_WR), 0);
    NT_VERIFY(nt::waitFor([&] { return static_cast<bool>(m_deferred); }, 2000));
    (void)nt::waitFor([] { return false; }, 50);
    m_deferred(Json{{"answered", "later"}});

    std::string data;
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 2;
    }, 2000));
    const auto lines = splitByNewline(data);
    NT_COMPARE(muzaiten::native::getString(parseObj(lines[0]), "answered"), std::string("later"));
    NT_VERIFY(muzaiten::native::getBool(parseObj(lines[1]), "ok"));
    // With everything answered, the server closes its side too.
    NT_VERIFY(nt::waitFor([&] { return m_server->connectedClientCount() == 0; }, 2000));
}

void IpcServerTest::multiplexedRequestsBypassHeadOfLineBlockingAndPreserveFifo()
{
    std::unordered_map<std::string, IpcServer::Reply> held;
    int disconnects = 0;
    m_server->setHandler([&](const std::string &command, const Json &args) -> Json {
        if (command == "hold") {
            const std::string tag = muzaiten::native::getString(args, "tag");
            auto r = m_server->deferReply([&disconnects]() { ++disconnects; });
            if (!r) {
                return Json{{"error", "refused"}};
            }
            held.insert_or_assign(tag, std::move(r));
            return Json::object();
        }
        if (command == "echo") {
            return Json{{"echoed", args}};
        }
        return Json{{"error", "unknown command"}};
    });

    // 1. Multiplexed requests with integer and string request_id reply immediately
    //    out-of-order while earlier deferred multiplexed requests remain pending.
    {
        nt::TestSocket socket;
        socket.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));

        socket.write(
            R"({"command":"hold","request_id":101,"args":{"tag":"m1"}})" "\n"
            R"({"command":"echo","request_id":102,"args":{"n":2}})" "\n"
            R"({"request_id":"err-3"})" "\n"
            R"({"command":"hold","request_id":"req-4","args":{"tag":"m4"}})" "\n");
        socket.flush();

        std::string data;
        NT_VERIFY(nt::waitFor([&] {
            data += socket.readAll();
            return countChar(data, '\n') >= 2 && held.contains("m1") && held.contains("m4");
        }, 2000));

        const auto earlyLines = splitByNewline(data);
        NT_COMPARE(earlyLines.size(), std::size_t{3}); // 2 lines + trailing empty
        const Json rep2 = parseObj(earlyLines[0]);
        NT_VERIFY(muzaiten::native::getBool(rep2, "ok"));
        NT_COMPARE(muzaiten::native::getInt64(rep2, "request_id"), std::int64_t{102});
        NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(rep2, "echoed"), "n"), 2);

        const Json rep3 = parseObj(earlyLines[1]);
        NT_VERIFY(!muzaiten::native::getBool(rep3, "ok"));
        NT_COMPARE(muzaiten::native::getString(rep3, "request_id"), std::string("err-3"));

        // Answer m4 BEFORE m1 -> m4 must arrive immediately without waiting for m1.
        data.clear();
        held.at("m4")(Json{{"tag", "m4"}});
        NT_VERIFY(nt::waitFor([&] {
            data += socket.readAll();
            return countChar(data, '\n') >= 1;
        }, 2000));
        const Json rep4 = parseObj(data.substr(0, data.find('\n')));
        NT_VERIFY(muzaiten::native::getBool(rep4, "ok"));
        NT_COMPARE(muzaiten::native::getString(rep4, "request_id"), std::string("req-4"));
        NT_COMPARE(muzaiten::native::getString(rep4, "tag"), std::string("m4"));

        // Answer m1 twice -> second call must be ignored.
        data.clear();
        held.at("m1")(Json{{"tag", "m1"}});
        held.at("m1")(Json{{"tag", "m1-dup"}});
        NT_VERIFY(nt::waitFor([&] {
            data += socket.readAll();
            return countChar(data, '\n') >= 1;
        }, 2000));
        NT_WAIT(50);
        data += socket.readAll();
        NT_COMPARE(countChar(data, '\n'), std::size_t{1});
        const Json rep1 = parseObj(data.substr(0, data.find('\n')));
        NT_VERIFY(muzaiten::native::getBool(rep1, "ok"));
        NT_COMPARE(muzaiten::native::getInt64(rep1, "request_id"), std::int64_t{101});
        NT_COMPARE(muzaiten::native::getString(rep1, "tag"), std::string("m1"));
    }

    // 2. Mixed FIFO + multiplexed on the same connection: multiplexed replies bypass
    //    pending FIFO requests while later FIFO requests still obey strict FIFO order.
    held.clear();
    {
        nt::TestSocket socket;
        socket.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));

        socket.write(
            R"({"command":"hold","args":{"tag":"f0"}})" "\n"
            R"({"command":"echo","request_id":77,"args":{"mux":true}})" "\n"
            R"({"command":"echo","args":{"fifo":1}})" "\n");
        socket.flush();

        std::string data;
        NT_VERIFY(nt::waitFor([&] {
            data += socket.readAll();
            return countChar(data, '\n') >= 1 && held.contains("f0");
        }, 2000));
        NT_WAIT(50);
        data += socket.readAll();
        NT_COMPARE(countChar(data, '\n'), std::size_t{1}); // Only mux reply 77 arrived; FIFO echo is still behind f0.
        const Json muxRep = parseObj(data.substr(0, data.find('\n')));
        NT_VERIFY(muzaiten::native::getBool(muxRep, "ok"));
        NT_COMPARE(muzaiten::native::getInt64(muxRep, "request_id"), std::int64_t{77});

        data.clear();
        held.at("f0")(Json{{"tag", "f0"}});
        NT_VERIFY(nt::waitFor([&] {
            data += socket.readAll();
            return countChar(data, '\n') >= 2;
        }, 2000));
        const auto fifoLines = splitByNewline(data);
        const Json f0Rep = parseObj(fifoLines[0]);
        const Json f1Rep = parseObj(fifoLines[1]);
        NT_VERIFY(!f0Rep.contains("request_id"));
        NT_COMPARE(muzaiten::native::getString(f0Rep, "tag"), std::string("f0"));
        NT_VERIFY(!f1Rep.contains("request_id"));
        NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(f1Rep, "echoed"), "fifo"), 1);
    }

    // 3. Multiplexed deferred backpressure echoes request_id and disconnect handlers still fire.
    held.clear();
    disconnects = 0;
    IpcServer::ClientLimits tight;
    tight.maxPendingDeferredReplies = 1;
    m_server->setLimits(tight);
    {
        nt::TestSocket socket;
        socket.connectToServer(m_path);
        NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));

        socket.write(
            R"({"command":"hold","request_id":201,"args":{"tag":"bp1"}})" "\n"
            R"({"command":"hold","request_id":202,"args":{"tag":"bp2"}})" "\n");
        socket.flush();

        std::string data;
        NT_VERIFY(nt::waitFor([&] {
            data += socket.readAll();
            return countChar(data, '\n') >= 1;
        }, 2000));
        const Json bpRep = parseObj(data.substr(0, data.find('\n')));
        NT_VERIFY(!muzaiten::native::getBool(bpRep, "ok"));
        NT_COMPARE(muzaiten::native::getString(bpRep, "code"), std::string("client-backpressure"));
        NT_COMPARE(muzaiten::native::getInt64(bpRep, "request_id"), std::int64_t{202});

        socket.abort();
        NT_VERIFY(nt::waitFor([&] { return disconnects == 1; }, 2000));
    }
}

void IpcServerTest::headOfLineLargeReplySucceedsWhileOutOfOrderAndBackloggedEvict()
{
    IpcServer::ClientLimits tight;
    tight.maxOutboundBytes = 2048;
    tight.maxReadyReplyBytes = 2048;
    tight.maxPendingDeferredReplies = 4;
    m_server->setLimits(tight);

    IpcServer::Reply held;
    m_server->setHandler([&](const std::string &command, const Json &) -> Json {
        if (command == "hold") {
            held = m_server->deferReply();
            return Json::object();
        }
        if (command == "big") {
            return Json{{"blob", std::string(4096, 'Z')}};
        }
        return Json{{"ok_ping", true}};
    });

    // Head-of-line large reply > 2048 bytes succeeds on a healthy empty socket.
    const Json okBig = roundTrip(R"({"command":"big"})");
    NT_VERIFY(muzaiten::native::getBool(okBig, "ok"));
    NT_COMPARE(muzaiten::native::getString(okBig, "blob").size(), std::size_t{4096});
    NT_COMPARE(m_server->stats().evictedSlowClients, std::uint64_t{0});

    // Out-of-order large reply held behind a pending deferred request exceeds maxReadyReplyBytes and evicts.
    nt::TestSocket ooSocket;
    ooSocket.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return ooSocket.isConnected(); }, 2000));
    ooSocket.write(R"({"command":"hold"})" "\n" R"({"command":"big"})" "\n");
    NT_VERIFY(nt::waitFor([&] { return m_server->stats().evictedSlowClients == 1; }, 2000));
    NT_COMPARE(m_server->stats().lastEvictionReason, std::string("ready-reply-buffer-exceeded"));
}

void IpcServerTest::refusedDeferReplyReturnsEmptyCallable()
{
    IpcServer::ClientLimits tight;
    tight.maxPendingDeferredReplies = 2;
    m_server->setLimits(tight);

    std::vector<IpcServer::Reply> replies;
    int sideEffects = 0;
    m_server->setHandler([&](const std::string &command, const Json &) -> Json {
        if (command == "defer") {
            auto r = m_server->deferReply();
            if (!r) {
                return Json{{"error", "refused"}};
            }
            ++sideEffects;
            replies.push_back(std::move(r));
            return Json::object();
        }
        return Json::object();
    });

    nt::TestSocket socket;
    socket.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));
    socket.write(R"({"command":"defer"})" "\n" R"({"command":"defer"})" "\n" R"({"command":"defer"})" "\n");
    NT_VERIFY(nt::waitFor([&] { return m_server->stats().refusedDeferredReplies == 1; }, 2000));
    NT_COMPARE(sideEffects, 2);
    NT_COMPARE(replies.size(), std::size_t{2});

    replies[0](Json{{"n", 0}});
    replies[1](Json{{"n", 1}});
    std::string data;
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 3;
    }, 2000));
    const auto lines = splitByNewline(data);
    NT_COMPARE(muzaiten::native::getInt(parseObj(lines[0]), "n"), 0);
    NT_COMPARE(muzaiten::native::getInt(parseObj(lines[1]), "n"), 1);
    NT_COMPARE(muzaiten::native::getString(parseObj(lines[2]), "code"), std::string("client-backpressure"));
    NT_COMPARE(sideEffects, 2);
}

void IpcServerTest::bulkArtworkDeferCapReservesInteractiveSlots()
{
    IpcServer::ClientLimits limits = m_server->limits();
    limits.maxPendingDeferredReplies = 8;
    limits.maxPendingArtworkDeferredReplies = 3;
    m_server->setLimits(limits);

    std::vector<IpcServer::Reply> artReplies;
    std::vector<IpcServer::Reply> interactiveReplies;
    m_server->setHandler([this, &artReplies, &interactiveReplies](const std::string &command, const Json &) -> Json {
        if (command == "art") {
            auto reply = m_server->deferReply(IpcServer::DeferCategory::BulkArtwork);
            if (!reply) {
                return Json::object();
            }
            artReplies.push_back(std::move(reply));
            return Json::object();
        }
        if (command == "interactive") {
            auto reply = m_server->deferReply(IpcServer::DeferCategory::Interactive);
            if (!reply) {
                return Json::object();
            }
            interactiveReplies.push_back(std::move(reply));
            return Json::object();
        }
        return Json::object();
    });

    nt::TestSocket socket;
    socket.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));

    // Saturate the bulk artwork cap (3) and trigger 1 backpressured artwork refusal,
    // then immediately send 5 interactive deferred requests (fills remaining 5 of 8 slots).
    std::string batch;
    for (int i = 1; i <= 4; ++i) {
        batch += R"({"command":"art","request_id":)" + std::to_string(i) + "}\n";
    }
    for (int i = 10; i < 15; ++i) {
        batch += R"({"command":"interactive","request_id":)" + std::to_string(i) + "}\n";
    }
    socket.write(batch);

    NT_VERIFY(nt::waitFor([&] {
        return artReplies.size() == 3 && interactiveReplies.size() == 5
            && m_server->stats().refusedDeferredReplies == 1;
    }, 2000));

    // The 4th artwork request already replied immediately with client-backpressure.
    std::string data;
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 1;
    }, 2000));
    const Json refused = parseObj(data.substr(0, data.find('\n')));
    NT_COMPARE(muzaiten::native::getBool(refused, "ok"), false);
    NT_COMPARE(muzaiten::native::getString(refused, "code"), std::string("client-backpressure"));
    NT_COMPARE(muzaiten::native::getInt(refused, "request_id"), 4);

    // Answer all interactive & artwork replies; verify slots drain cleanly and bulk artwork works again.
    for (std::size_t i = 0; i < interactiveReplies.size(); ++i) {
        interactiveReplies[i](Json{{"kind", "interactive"}, {"idx", static_cast<int>(i)}});
    }
    for (std::size_t i = 0; i < artReplies.size(); ++i) {
        artReplies[i](Json{{"kind", "art"}, {"idx", static_cast<int>(i)}});
    }
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 9;
    }, 2000));
    artReplies.clear();

    socket.write(R"({"command":"art","request_id":99})" "\n");
    NT_VERIFY(nt::waitFor([&] { return artReplies.size() == 1; }, 2000));
    artReplies[0](Json{{"kind", "art-after-drain"}});
    NT_VERIFY(nt::waitFor([&] {
        data += socket.readAll();
        return countChar(data, '\n') >= 10;
    }, 2000));
}

void IpcServerTest::profileLockCoordinatesWithRuntimeListener()
{
    nt::TempDir stateRoot;
    NT_VERIFY(stateRoot.isValid());
    nt::ScopedEnv runtimeEnv("XDG_RUNTIME_DIR", stateRoot.pathString());

    const std::string stateDir = stateRoot.pathString();
    IpcServer::ProfileLock owner;
    NT_VERIFY2(owner.acquire(stateDir), owner.lastError());
    NT_VERIFY(owner.isHeld());

    IpcServer::ProfileLock contender;
    NT_VERIFY(!contender.acquire(stateDir));
    NT_VERIFY(!contender.lastError().empty());

    // Runtime socket in the same owning process succeeds while ProfileLock holds muzaiten.lock.
    IpcServer runtimeServer;
    NT_VERIFY2(runtimeServer.listenForRuntime(stateDir), runtimeServer.lastError());
    NT_COMPARE(runtimeServer.serverPath(), IpcSocket::serverPath(stateDir));

    owner.release();
    NT_VERIFY(!owner.isHeld());
    NT_VERIFY2(contender.acquire(stateDir), contender.lastError());
}

void IpcServerTest::desktopRemoteLockCoexistsWithProfileLockAndBlocksSecondDesktop()
{
    nt::TempDir stateRoot;
    NT_VERIFY(stateRoot.isValid());
    nt::ScopedEnv runtimeEnv("XDG_RUNTIME_DIR", stateRoot.pathString());

    const std::string stateDir = stateRoot.pathString();

    // 1. Standalone runtime owns ProfileLock + runtime socket; remote desktop
    //    acquires desktop.lock + desktop control socket without colliding.
    {
        IpcServer::ProfileLock runtimeLock;
        NT_VERIFY2(runtimeLock.acquire(stateDir), runtimeLock.lastError());
        IpcServer runtimeServer;
        NT_VERIFY2(runtimeServer.listenForRuntime(stateDir), runtimeServer.lastError());

        IpcServer remoteDesktop;
        NT_VERIFY2(remoteDesktop.listenForDesktopRemote(stateDir), remoteDesktop.lastError());
        NT_COMPARE(remoteDesktop.serverPath(), IpcSocket::controlPath(stateDir));

        // A second remote desktop or in-process desktop is blocked.
        IpcServer secondRemote;
        NT_VERIFY(!secondRemote.listenForDesktopRemote(stateDir));
        IpcServer secondInProcess;
        NT_VERIFY(!secondInProcess.listenForDesktop(stateDir));
    }

    // 2. In-process desktop acquires both profile.lock and desktop.lock,
    //    preventing a remote desktop from stealing desktop.sock.
    {
        IpcServer inProcessDesktop;
        NT_VERIFY2(inProcessDesktop.listenForDesktop(stateDir), inProcessDesktop.lastError());
        IpcServer remoteContender;
        NT_VERIFY(!remoteContender.listenForDesktopRemote(stateDir));
        IpcServer::ProfileLock runtimeContender;
        NT_VERIFY(!runtimeContender.acquire(stateDir));
    }
}

void IpcServerTest::socketPathsHandleShortLongAndOverlongCleanly()
{
    auto runtimeGuard = nt::ScopedEnv::preserve("XDG_RUNTIME_DIR");

    // (a) Short paths stay byte-for-byte unchanged.
    {
        nt::TempDir shortRoot;
        NT_VERIFY(shortRoot.isValid());
        NT_VERIFY(shortRoot.mkpath("r"));
        const std::string shortRun = shortRoot.filePathString("r");
        ::setenv("XDG_RUNTIME_DIR", shortRun.c_str(), 1);

        const std::string stateDir = shortRoot.filePathString("state");
        const std::string sha1Prefix = sha1Hex(stateDir).substr(0, 8);
        const std::string expectedServer = shortRun + "/muzaiten-" + sha1Prefix + ".sock";
        const std::string expectedControl = shortRun + "/mzt-ctl-" + IpcSocket::profileId(stateDir).substr(0, 24);
        NT_VERIFY(expectedServer.size() <= static_cast<std::size_t>(IpcSocket::kMaxAutoSocketPathBytes));
        NT_VERIFY(expectedControl.size() <= static_cast<std::size_t>(IpcSocket::kMaxAutoSocketPathBytes));
        NT_COMPARE(IpcSocket::serverPath(stateDir), expectedServer);
        NT_COMPARE(IpcSocket::controlPath(stateDir), expectedControl);
    }

    // (b) Long profile/runtime root whose natural socket paths exceed 115 bytes
    //     uses the deterministic private fallback directory and serves cleanly.
    {
        nt::TempDir base;
        NT_VERIFY(base.isValid());
        const std::string longSegment = "very-long-profile-runtime-segment-0123456789abcdef";
        const std::string longRunRel = longSegment + "/" + longSegment;
        const std::string longStateRel = longSegment + "/profile/state";
        NT_VERIFY(base.mkpath(longRunRel));
        NT_VERIFY(base.mkpath(longStateRel));
        const std::string longRun = base.filePathString(longRunRel);
        const std::string longState = base.filePathString(longStateRel);
        ::setenv("XDG_RUNTIME_DIR", longRun.c_str(), 1);

        const std::string naturalServer = longRun + "/muzaiten-01234567.sock";
        NT_VERIFY(naturalServer.size() >= 115);

        const std::string expectedPrefix = "/tmp/mzt-" + std::to_string(static_cast<unsigned long long>(::geteuid()))
            + "-" + IpcSocket::profileId(longState).substr(0, 16);
        const std::string runtimeSock = IpcSocket::serverPath(longState);
        const std::string controlSock = IpcSocket::controlPath(longState);
        NT_COMPARE(runtimeSock, expectedPrefix + "/r.sock");
        NT_COMPARE(controlSock, expectedPrefix + "/c.sock");
        NT_VERIFY(runtimeSock.size() <= static_cast<std::size_t>(IpcSocket::kMaxAutoSocketPathBytes));
        NT_VERIFY(controlSock.size() <= static_cast<std::size_t>(IpcSocket::kMaxAutoSocketPathBytes));

        const auto cleanupFallbackDir = nt::makeScopeGuard([&] {
            ::unlink(runtimeSock.c_str());
            ::unlink(controlSock.c_str());
            ::rmdir(expectedPrefix.c_str());
        });

        IpcServer runtimeServer;
        runtimeServer.setHandler([](const std::string &cmd, const Json &) -> Json {
            return Json{{"cmd", cmd}};
        });
        NT_VERIFY2(runtimeServer.listenForRuntime(longState), runtimeServer.lastError());
        NT_COMPARE(runtimeServer.serverPath(), runtimeSock);

        struct stat st {};
        NT_COMPARE(::lstat(expectedPrefix.c_str(), &st), 0);
        NT_VERIFY(S_ISDIR(st.st_mode));
        NT_COMPARE(st.st_uid, ::geteuid());
        NT_COMPARE(st.st_mode & 0777, mode_t{0700});

        IpcServer desktopServer;
        NT_VERIFY2(desktopServer.listenForDesktopRemote(longState), desktopServer.lastError());
        NT_COMPARE(desktopServer.serverPath(), controlSock);

        nt::TestSocket client;
        client.connectToServer(runtimeSock);
        NT_VERIFY2(nt::waitFor([&] { return client.isConnected(); }, 2000),
                   "failed to connect to runtime socket");
        client.write("{\"command\":\"ping\"}\n");
        client.flush();
        NT_VERIFY(nt::waitFor([&] { return client.canReadLine(); }, 2000));
        const Json reply = parseObj(client.readLine());
        NT_VERIFY(muzaiten::native::getBool(reply, "ok"));
        NT_COMPARE(muzaiten::native::getString(reply, "cmd"), std::string("ping"));
        client.disconnectFromServer();
    }

    // (b2) Symlink at the private fallback directory is refused cleanly.
    {
        nt::TempDir base;
        NT_VERIFY(base.isValid());
        const std::string fakeState = base.filePathString("symlink-target-state");
        const std::string fallbackDir = "/tmp/mzt-" + std::to_string(static_cast<unsigned long long>(::geteuid()))
            + "-" + IpcSocket::profileId(fakeState).substr(0, 16);
        ::unlink(fallbackDir.c_str());
        NT_COMPARE(::symlink(base.pathString().c_str(), fallbackDir.c_str()), 0);
        const auto unlinkGuard = nt::makeScopeGuard([&] { ::unlink(fallbackDir.c_str()); });

        std::string err;
        NT_VERIFY(!IpcSocket::ensureSocketDirectory(fallbackDir + "/r.sock", &err));
        NT_VERIFY(!err.empty());
    }

    // (c) Overlong explicit socket override returns an actionable error without aborting.
    {
        const std::string overlong = "/tmp/" + std::string(120, 'x') + ".sock";
        NT_VERIFY(overlong.size() > static_cast<std::size_t>(IpcSocket::kMaxUnixSocketPathBytes));

        std::string err;
        NT_VERIFY(!IpcSocket::validateSocketPath(overlong, &err));
        NT_VERIFY(err.find("107") != std::string::npos);

        IpcServer srv;
        NT_VERIFY(!srv.listen(overlong));
        NT_VERIFY(srv.lastError().find("107") != std::string::npos);

        RuntimeIpcClient client;
        std::vector<std::string> errors;
        client.transportError.connect([&](const std::string &e) { errors.push_back(e); });
        client.connectToSocket(overlong);
        NT_COMPARE(errors.size(), std::size_t{1});
        NT_VERIFY(errors.front().find("107") != std::string::npos);
    }
}

void IpcServerTest::argsTierDoesNotCollideWithEnvelopeTierAndHashesDistinctly()
{
    std::vector<std::uint8_t> hash256;
    std::vector<std::uint8_t> hash512;
    m_server->setHandler([this, &hash256, &hash512](const std::string &command, const Json &args) -> Json {
        if (command == "explain") {
            const int tier = muzaiten::native::getInt(args, "tier", -1);
            if (const auto *req = m_server->currentRequest()) {
                if (tier == 256) {
                    hash256 = req->canonicalPayloadHash;
                }
                if (tier == 512) {
                    hash512 = req->canonicalPayloadHash;
                }
            }
            return Json{{"received_tier", tier}};
        }
        return Json{{"cmd", command}};
    });

    const Json rep256 = roundTrip("{\"command\":\"explain\",\"args\":{\"tier\":256}}\n");
    NT_VERIFY2(muzaiten::native::getBool(rep256, "ok"), muzaiten::native::dumpJsonSafe(rep256));
    NT_COMPARE(muzaiten::native::getInt(rep256, "received_tier"), 256);

    const Json rep512 = roundTrip("{\"command\":\"explain\",\"args\":{\"tier\":512}}\n");
    NT_VERIFY2(muzaiten::native::getBool(rep512, "ok"), muzaiten::native::dumpJsonSafe(rep512));
    NT_COMPARE(muzaiten::native::getInt(rep512, "received_tier"), 512);
    NT_VERIFY(!hash256.empty());
    NT_VERIFY(!hash512.empty());
    NT_VERIFY(hash256 != hash512);

    // Top-level "tier" envelope still validates and rejects unknown access tiers.
    const Json badTopTier = roundTrip("{\"command\":\"explain\",\"tier\":\"bogus\",\"args\":{\"tier\":512}}\n");
    NT_VERIFY(!muzaiten::native::getBool(badTopTier, "ok"));
    NT_COMPARE(muzaiten::native::getString(badTopTier, "code"), std::string("invalid-tier"));
}

void IpcServerTest::unsetXdgRuntimeDirUsesPrivateFallbackDirectory()
{
    auto runtimeGuard = nt::ScopedEnv::unset("XDG_RUNTIME_DIR");

    nt::TempDir stateRoot;
    NT_VERIFY(stateRoot.isValid());
    const std::string stateDir = stateRoot.filePathString("state");
    const std::string expectedPrefix = "/tmp/mzt-" + std::to_string(static_cast<unsigned long long>(::geteuid()))
        + "-" + IpcSocket::profileId(stateDir).substr(0, 16);
    NT_COMPARE(IpcSocket::serverPath(stateDir), expectedPrefix + "/r.sock");
    NT_COMPARE(IpcSocket::controlPath(stateDir), expectedPrefix + "/c.sock");
}

void IpcServerTest::updateWatchRearmsAfterDisableBoth()
{
    std::uint64_t seenConnId = 0;
    m_server->setHandler([this, &seenConnId](const std::string &command, const Json &args) -> Json {
        seenConnId = m_server->currentIpcClientId();
        if (command == "echo") {
            return Json{{"echoed", args}};
        }
        return Json{{"cmd", command}};
    });

    nt::TestSocket socket;
    socket.connectToServer(m_path);
    NT_VERIFY(nt::waitFor([&] { return socket.isConnected(); }, 2000));

    // 1. Initial request establishes connection and confirms fd is watched.
    socket.write(R"({"command":"echo","args":{"step":1}})" "\n");
    std::string firstReply;
    NT_VERIFY(nt::waitFor([&] {
        firstReply += socket.readAll();
        return firstReply.find('\n') != std::string::npos;
    }, 2000));
    NT_VERIFY(seenConnId != 0);
    NT_VERIFY(m_server->testIsClientWatched(seenConnId));

    // 2. Disable both read and write -> updateWatch removes fd from epoll.
    NT_VERIFY(m_server->testSetClientWatchFlags(seenConnId, false, false));
    NT_VERIFY(!m_server->testIsClientWatched(seenConnId));

    // Send a request while unwatched; server must not read it yet.
    socket.write(R"({"command":"echo","args":{"step":2}})" "\n");
    NT_WAIT(50);
    NT_VERIFY(socket.readAll().empty());

    // 3. Re-enable read -> updateWatch must re-add fd to epoll and resume traffic.
    NT_VERIFY(m_server->testSetClientWatchFlags(seenConnId, true, false));
    NT_VERIFY(m_server->testIsClientWatched(seenConnId));

    std::string secondReply;
    NT_VERIFY(nt::waitFor([&] {
        secondReply += socket.readAll();
        return secondReply.find('\n') != std::string::npos;
    }, 2000));
    const Json secondObj = parseObj(secondReply.substr(0, secondReply.find('\n')));
    NT_VERIFY(muzaiten::native::getBool(secondObj, "ok"));
    NT_COMPARE(muzaiten::native::getInt(muzaiten::native::getObjectOrEmpty(secondObj, "echoed"), "step"), 2);

    // 4. Disable both again, then push a large event that fills kernel send buffer
    //    so writeAndFlush triggers setWriteEnabled(true) from unwatched state.
    NT_VERIFY(m_server->testSetClientWatchFlags(seenConnId, false, false));
    NT_VERIFY(!m_server->testIsClientWatched(seenConnId));

    const std::string bigBlob(512 * 1024, 'z');
    NT_VERIFY(m_server->sendEventToClient(seenConnId, Json{
        {"type", "rearm-write-test"},
        {"blob", bigBlob},
    }));
    // Either all bytes fit in the socket buffer immediately or write watch re-armed.
    std::string pushed;
    NT_VERIFY(nt::waitFor([&] {
        pushed += socket.readAll();
        return pushed.find('\n') != std::string::npos;
    }, 3000));
    const Json pushedObj = parseObj(pushed.substr(0, pushed.find('\n')));
    NT_COMPARE(muzaiten::native::getString(pushedObj, "type"), std::string("rearm-write-test"));
    NT_COMPARE(muzaiten::native::getString(pushedObj, "blob").size(), bigBlob.size());
}

NT_MAIN(IpcServerTest)
