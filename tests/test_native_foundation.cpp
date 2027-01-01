#include "native/BackgroundHttpClient.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/HttpClient.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/LruCache.h"
#include "native/NetAddr.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include "native/Signal.h"
#include "native/Sockets.h"
#include "native/SqliteDb.h"
#include "native/ThreadPool.h"
#include "native/Url.h"
#include "native/Utf8.h"
#include "native/Xml.h"

#include <atomic>
#include <barrier>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace muzaiten::native;

namespace {

constexpr const char *kTwoAddressHost = "two-addresses.test";

} // namespace

// Stands in for a name with two addresses, 127.0.0.2 and then 127.0.0.1.
extern "C" int getaddrinfo(const char *node, const char *service, const addrinfo *hints, addrinfo **res)
{
    static const auto real = reinterpret_cast<decltype(&::getaddrinfo)>(::dlsym(RTLD_NEXT, "getaddrinfo"));
    if (node == nullptr || std::strcmp(node, kTwoAddressHost) != 0
        || (hints != nullptr && (hints->ai_flags & AI_NUMERICHOST) != 0)) {
        return real(node, service, hints, res);
    }
    const int first = real("127.0.0.2", service, hints, res);
    return first != 0 ? first : real("127.0.0.1", service, hints, &(*res)->ai_next);
}

namespace {

int gFailures = 0;

#define CHECK(cond)                                                                               \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "]: " #cond << "\n";          \
            ++gFailures;                                                                          \
            return;                                                                               \
        }                                                                                         \
    } while (false)

#define CHECK_MSG(cond, msg)                                                                      \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "FAIL [" << __FILE__ << ":" << __LINE__ << "]: " #cond                   \
                      << " (" << (msg) << ")\n";                                                  \
            ++gFailures;                                                                          \
            return;                                                                               \
        }                                                                                         \
    } while (false)

struct TempDir {
    std::filesystem::path path;

    TempDir()
    {
        const auto base = std::filesystem::temp_directory_path();
        path = base / ("mzt-native-test-" + std::to_string(::getpid()) + "-" + randomHex(6));
        std::filesystem::create_directories(path);
    }

    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// ---------------------------------------------------------------------------
// 1. EventLoop tests
// ---------------------------------------------------------------------------

void testEventLoopTimersAndPost()
{
    EventLoop loop;
    CHECK(loop.isOnLoopThread());
    CHECK(!loop.isRunning());

    std::vector<int> order;
    bool cancelledFired = false;

    const auto cancelledId = loop.scheduleAfter(std::chrono::milliseconds(20), [&]() {
        cancelledFired = true;
    });
    CHECK(cancelledId != 0);
    CHECK(loop.cancelTimer(cancelledId));
    CHECK(!loop.cancelTimer(cancelledId));

    loop.scheduleAfter(std::chrono::milliseconds(50), [&]() {
        order.push_back(2);
    });
    loop.scheduleAfter(std::chrono::milliseconds(10), [&]() {
        order.push_back(1);
    });

    int repeatCount = 0;
    EventLoop::TimerId repeatId = 0;
    repeatId = loop.scheduleEvery(std::chrono::milliseconds(15), [&]() {
        ++repeatCount;
        if (repeatCount == 3) {
            CHECK(loop.cancelTimer(repeatId));
        }
    });

    // Cross-thread post wakes the loop and quits after timers settle.
    std::atomic<bool> crossThreadRan{false};
    std::atomic<bool> sawOnLoopThread{false};
    std::jthread worker([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(90));
        CHECK(!loop.isOnLoopThread());
        loop.post([&]() {
            crossThreadRan.store(true);
            sawOnLoopThread.store(loop.isOnLoopThread());
            loop.quit();
        });
    });

    loop.run();
    worker.join();

    CHECK(!cancelledFired);
    CHECK(order.size() == 2 && order[0] == 1 && order[1] == 2);
    CHECK(repeatCount == 3);
    CHECK(crossThreadRan.load());
    CHECK(sawOnLoopThread.load());
    CHECK(!loop.isRunning());

    // Verify loop can be run again cleanly after quit().
    bool secondRunWorked = false;
    loop.post([&]() {
        secondRunWorked = true;
        loop.quit();
    });
    loop.run();
    CHECK(secondRunWorked);
}

// Several timers can fall due before the loop gets to run. Cancelling one from
// the callback of another must still stop it.
void testEventLoopCancelsTimerOfSameBatch()
{
    EventLoop loop;
    bool cancelled = false;
    bool cancelledFired = false;
    bool laterFired = false;
    EventLoop::TimerId victim = 0;

    loop.scheduleAfter(std::chrono::milliseconds(1), [&]() { cancelled = loop.cancelTimer(victim); });
    victim = loop.scheduleAfter(std::chrono::milliseconds(2), [&]() { cancelledFired = true; });
    loop.scheduleAfter(std::chrono::milliseconds(3), [&]() { laterFired = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    while (loop.runOnce(0)) {
    }
    CHECK(cancelled);
    CHECK(!cancelledFired);
    CHECK(laterFired);
    CHECK(!loop.cancelTimer(victim));
    CHECK(loop.timerHeapSize() == 0);

    // A one-shot timer is no longer pending while its own callback runs.
    EventLoop::TimerId self = 0;
    bool selfCancelled = true;
    self = loop.scheduleAfter(std::chrono::milliseconds(0), [&]() { selfCancelled = loop.cancelTimer(self); });
    while (loop.runOnce(0)) {
    }
    CHECK(!selfCancelled);
}

void testEventLoopFdWatchAndAliveGuard()
{
    EventLoop loop;

    // Pipe FD watch with self-removal inside callback.
    int pipeFds[2] = {-1, -1};
    CHECK(::pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC) == 0);

    std::string received;
    bool removedInsideCallback = false;
    CHECK(loop.addFd(pipeFds[0], EPOLLIN, [&](uint32_t events) {
        if ((events & EPOLLIN) != 0) {
            char buf[64];
            const ssize_t n = ::read(pipeFds[0], buf, sizeof(buf));
            if (n > 0) {
                received.append(buf, static_cast<size_t>(n));
            }
            removedInsideCallback = loop.removeFd(pipeFds[0]);
            loop.quit();
        }
    }));

    const char msg[] = "hello-epoll";
    CHECK(::write(pipeFds[1], msg, sizeof(msg) - 1) == static_cast<ssize_t>(sizeof(msg) - 1));
    loop.run();
    ::close(pipeFds[0]);
    ::close(pipeFds[1]);

    CHECK(received == "hello-epoll");
    CHECK(removedInsideCallback);

    // One wait lasts until the timer is due. Ending early costs a second wakeup.
    for (int i = 0; i < 20; ++i) {
        bool fired = false;
        loop.scheduleAfter(std::chrono::milliseconds(3), [&]() { fired = true; });
        loop.runOnce(0);
        loop.runOnce(-1);
        CHECK(fired);
    }

    // AliveGuard / AliveToken + postGuarded.
    int liveCalls = 0;
    int deadCalls = 0;
    {
        AliveGuard guard;
        const AliveToken tok = guard.token();
        CHECK(tok.alive());
        postGuarded(loop, tok, [&]() { ++liveCalls; });
        loop.runOnce(0);
        CHECK(liveCalls == 1);

        // Enqueue while alive, then destroy guard before running loop.
        postGuarded(loop, tok, [&]() { ++deadCalls; });
    }
    loop.runOnce(0);
    CHECK(deadCalls == 0);

    // AliveGuard::reset invalidates old tokens and issues fresh alive token.
    AliveGuard resetGuard;
    const AliveToken oldTok = resetGuard.token();
    resetGuard.reset();
    const AliveToken newTok = resetGuard.token();
    CHECK(!oldTok.alive());
    CHECK(newTok.alive());
}

// ---------------------------------------------------------------------------
// 2. ThreadPool tests
// ---------------------------------------------------------------------------

void testThreadPool()
{
    ThreadPool pool(4, "mzt-test");
    CHECK(pool.workerCount() == 4);

    // Concurrent futures.
    std::vector<std::future<int>> futures;
    for (int i = 0; i < 32; ++i) {
        futures.push_back(pool.submit([i]() {
            return i * i;
        }));
    }
    for (int i = 0; i < 32; ++i) {
        CHECK(futures[static_cast<size_t>(i)].get() == i * i);
    }

    // Void future.
    std::atomic<int> voidCounter{0};
    auto voidFut = pool.submit([&]() { voidCounter.fetch_add(1); });
    voidFut.get();
    CHECK(voidCounter.load() == 1);

    // submitTo delivering result onto EventLoop thread.
    EventLoop loop;
    int deliveredValue = 0;
    bool deliveredOnLoop = false;
    bool workOffLoop = false;

    pool.submitTo(
        loop,
        [&]() {
            workOffLoop = !loop.isOnLoopThread();
            return 4242;
        },
        [&](int val) {
            deliveredValue = val;
            deliveredOnLoop = loop.isOnLoopThread();
            loop.quit();
        });
    loop.run();

    CHECK(workOffLoop);
    CHECK(deliveredOnLoop);
    CHECK(deliveredValue == 4242);

    // Guarded submitTo skips callback after AliveGuard is destroyed.
    std::atomic<bool> guardedCallbackRan{false};
    {
        AliveGuard guard;
        pool.submitTo(
            loop,
            guard.token(),
            []() {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                return 99;
            },
            [&](int) {
                guardedCallbackRan.store(true);
            });
    }
    // Wait long enough for the worker to finish and verify callback never fires.
    loop.scheduleAfter(std::chrono::milliseconds(80), [&]() { loop.quit(); });
    loop.run();
    CHECK(!guardedCallbackRan.load());

    // waitForIdle drains detached work cleanly.
    std::atomic<int> detachedDone{0};
    for (int i = 0; i < 8; ++i) {
        pool.submitDetached([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            detachedDone.fetch_add(1, std::memory_order_relaxed);
        });
    }
    pool.waitForIdle();
    CHECK(detachedDone.load() == 8);
    CHECK(pool.activeCount() == 0);
    CHECK(pool.pendingCount() == 0);

    // Process-wide global pool executes work and drains cleanly.
    auto globalFut = ThreadPool::global().submit([]() { return 1337; });
    CHECK(globalFut.get() == 1337);
    ThreadPool::global().waitForIdle();

    // Explicit shutdown drains cleanly and rejects later submits.
    pool.shutdown(true);
    auto rejectedFut = pool.submit([]() { return 1; });
    bool caught = false;
    try {
        (void)rejectedFut.get();
    } catch (const std::runtime_error &) {
        caught = true;
    }
    CHECK(caught);
}

// ---------------------------------------------------------------------------
// 3. SqliteDb tests
// ---------------------------------------------------------------------------

void testSqliteDb()
{
    TempDir tmp;
    const auto dbPath = tmp.path / "foundation.sqlite";

    SqliteOpenOptions opts;
    opts.walMode = true;
    opts.foreignKeys = true;
    opts.busyTimeoutMs = 4321;

    auto dbRes = SqliteDb::open(dbPath, opts);
    CHECK_MSG(dbRes.has_value(), dbRes.has_value() ? "" : dbRes.error());
    SqliteDb db = std::move(*dbRes);
    CHECK(db.isOpen());

    // Verify PRAGMAs.
    {
        auto s = db.prepare("PRAGMA journal_mode;");
        CHECK(s.has_value());
        auto row = s->step();
        CHECK(row.has_value() && *row);
        CHECK(toLowerAscii(s->columnText(0)) == "wal");
    }
    {
        auto s = db.prepare("PRAGMA foreign_keys;");
        CHECK(s.has_value());
        auto row = s->step();
        CHECK(row.has_value() && *row);
        CHECK(s->columnInt(0) == 1);
    }
    {
        auto s = db.prepare("PRAGMA busy_timeout;");
        CHECK(s.has_value());
        auto row = s->step();
        CHECK(row.has_value() && *row);
        CHECK(s->columnInt(0) == 4321);
    }

    CHECK(db.exec(
        "CREATE TABLE parents (id INTEGER PRIMARY KEY);"
        "CREATE TABLE items ("
        "  id INTEGER PRIMARY KEY,"
        "  parent_id INTEGER REFERENCES parents(id),"
        "  label TEXT,"
        "  score REAL,"
        "  payload BLOB,"
        "  optional_note TEXT"
        ");").has_value());

    CHECK(db.exec("INSERT INTO parents(id) VALUES (1);").has_value());

    // Foreign key violation rejected.
    CHECK(!db.exec("INSERT INTO items(parent_id, label) VALUES (999, 'bad');").has_value());

    // Typed positional & named binds, blobs, nulls.
    const std::vector<uint8_t> blobData{0x00, 0xDE, 0xAD, 0xBE, 0xEF, 0x00};
    {
        auto ins = db.prepare(
            "INSERT INTO items(parent_id, label, score, payload, optional_note) "
            "VALUES (:pid, :label, :score, :payload, :note);");
        CHECK(ins.has_value());
        CHECK(ins->bind(":pid", int64_t{1}));
        CHECK(ins->bind(":label", std::string_view("Track_100%")));
        CHECK(ins->bind(":score", 9.75));
        CHECK(ins->bindBlob(":payload", blobData));
        CHECK(ins->bindNull(":note"));
        CHECK(ins->exec().has_value());
        CHECK(db.lastInsertRowId() == 1);
        CHECK(db.changes() == 1);
    }

    {
        auto sel = db.prepare("SELECT id, parent_id, label, score, payload, optional_note FROM items WHERE id = ?1;");
        CHECK(sel.has_value());
        CHECK(sel->bind(1, 1));
        CHECK(sel->columnCount() == 6);
        auto row = sel->step();
        CHECK(row.has_value() && *row);
        CHECK(sel->columnInt64(0) == 1);
        CHECK(sel->columnInt(1) == 1);
        CHECK(sel->columnText(2) == "Track_100%");
        CHECK(sel->columnDouble(3) == 9.75);
        CHECK(sel->columnBlob(4) == blobData);
        CHECK(sel->columnIsNull(5));
        auto done = sel->step();
        CHECK(done.has_value() && !*done);
    }

    // SqliteTransaction automatic rollback on scope exit.
    {
        auto tx = SqliteTransaction::begin(db, SqliteTransaction::Mode::Immediate);
        CHECK(tx.has_value() && tx->active());
        CHECK(db.exec("INSERT INTO parents(id) VALUES (2);").has_value());
        // Drop without commit -> auto-rollback.
    }
    {
        auto sel = db.prepare("SELECT COUNT(*) FROM parents WHERE id = 2;");
        CHECK(sel.has_value());
        auto row = sel->step();
        CHECK(row.has_value() && *row && sel->columnInt(0) == 0);
    }

    // SqliteTransaction commit + nested SqliteSavepoint rollback/release.
    {
        auto tx = SqliteTransaction::begin(db);
        CHECK(tx.has_value());
        CHECK(db.exec("INSERT INTO parents(id) VALUES (3);").has_value());

        {
            auto sp = SqliteSavepoint::begin(db, "inner_rollback");
            CHECK(sp.has_value() && sp->active());
            CHECK(db.exec("INSERT INTO parents(id) VALUES (4);").has_value());
            CHECK(sp->rollback().has_value());
            CHECK(!sp->active());
        }
        {
            auto sp = SqliteSavepoint::begin(db);
            CHECK(sp.has_value() && sp->active());
            CHECK(db.exec("INSERT INTO parents(id) VALUES (5);").has_value());
            CHECK(sp->release().has_value());
        }
        CHECK(tx->commit().has_value());
    }
    {
        auto sel = db.prepare("SELECT id FROM parents ORDER BY id;");
        CHECK(sel.has_value());
        std::vector<int> ids;
        while (auto row = sel->step()) {
            if (!*row) {
                break;
            }
            ids.push_back(sel->columnInt(0));
        }
        CHECK((ids == std::vector<int>{1, 3, 5}));
    }

    // WAL checkpoint.
    auto ck = db.walCheckpoint(WalCheckpointMode::Truncate);
    CHECK_MSG(ck.has_value(), ck.has_value() ? "" : ck.error());

    // quoteIdent & escapeLike.
    CHECK(quoteIdent("tracks") == "\"tracks\"");
    CHECK(quoteIdent("bad\"name") == "\"bad\"\"name\"");
    CHECK(escapeLike("100%_a\\b") == "100\\%\\_a\\\\b");

    // Verify escaped LIKE query works end-to-end.
    {
        auto sel = db.prepare("SELECT COUNT(*) FROM items WHERE label LIKE ?1 ESCAPE '\\';");
        CHECK(sel.has_value());
        CHECK(sel->bind(1, escapeLike("Track_100%")));
        auto row = sel->step();
        CHECK(row.has_value() && *row && sel->columnInt(0) == 1);
    }

    // isInTransaction, tableHasColumn, ensureColumn, writeWalFrame, validateSchemaVersion.
    CHECK(!db.isInTransaction());
    {
        auto tx = SqliteTransaction::begin(db);
        CHECK(tx.has_value() && db.isInTransaction());
        CHECK(tx->commit().has_value());
    }
    CHECK(!db.isInTransaction());

    CHECK(db.path() == dbPath);
    CHECK(db.hasTable("items"));
    CHECK(!db.hasTable("no_such_table"));
    CHECK(db.tableHasColumn("items", "label"));
    CHECK(!db.tableHasColumn("items", "extra_col"));
    CHECK(db.ensureColumn("items", "extra_col", "extra_col INTEGER").has_value());
    CHECK(db.tableHasColumn("items", "extra_col"));
    // Idempotent second call.
    CHECK(db.ensureColumn("items", "extra_col", "extra_col INTEGER").has_value());
    CHECK(isBusyErrorCode(5));
    CHECK(isBusyErrorCode(6));
    CHECK(isBusyErrorCode(261));
    CHECK(!isBusyErrorCode(1));

    CHECK(db.exec("CREATE TABLE meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);").has_value());
    CHECK(db.validateSchemaVersion("meta", "schemaVersion", 5).has_value());
    CHECK(db.exec("INSERT INTO meta(key, value) VALUES('schemaVersion', '5');").has_value());
    CHECK(db.validateSchemaVersion("meta", "schemaVersion", 5).has_value());
    CHECK(!db.validateSchemaVersion("meta", "schemaVersion", 4).has_value());
    CHECK(db.writeWalFrame().has_value());

    // setWalHook observes committed WAL frames.
    std::string hookedPath;
    int hookedFrames = 0;
    CHECK(db.setWalHook([&](std::string_view file, int frames) {
        hookedPath.assign(file);
        hookedFrames = frames;
    }));
    CHECK(db.exec("INSERT INTO parents(id) VALUES (100);").has_value());
    CHECK(!hookedPath.empty() && hookedFrames > 0);
    CHECK(db.setWalHook({}));

    // SqliteErrorCapture nesting and first-error retention.
    {
        SqliteErrorCapture outer;
        {
            SqliteErrorCapture inner;
            SqliteErrorCapture::record("first inner");
            SqliteErrorCapture::record("second inner");
            CHECK(inner.error() == "first inner");
        }
        CHECK(outer.error().empty());
        SqliteErrorCapture::record("outer err");
        CHECK(outer.error() == "outer err");
    }
}

// ---------------------------------------------------------------------------
// 4. HttpClient tests (real local loopback TCP HTTP server)
// ---------------------------------------------------------------------------

struct LocalHttpServer {
    struct IncomingRequest {
        std::string method;
        std::string target;
        std::vector<HttpHeader> headers;
        std::string body;
    };

    using Handler = std::function<void(const IncomingRequest &req, int clientFd)>;

    int listenFd = -1;
    uint16_t port = 0;
    std::atomic<bool> stopFlag{false};
    Handler handler;
    std::thread acceptThread;
    std::mutex workerMutex;
    std::vector<std::thread> workers;

    explicit LocalHttpServer(Handler h)
        : handler(std::move(h))
    {
        listenFd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int one = 1;
        ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
        ::listen(listenFd, 16);

        socklen_t len = sizeof(addr);
        ::getsockname(listenFd, reinterpret_cast<sockaddr *>(&addr), &len);
        port = ntohs(addr.sin_port);

        acceptThread = std::thread([this]() { serveLoop(); });
    }

    ~LocalHttpServer()
    {
        stopFlag.store(true);
        if (listenFd >= 0) {
            ::shutdown(listenFd, SHUT_RDWR);
            ::close(listenFd);
            listenFd = -1;
        }
        if (acceptThread.joinable()) {
            acceptThread.join();
        }
        std::vector<std::thread> toJoin;
        {
            std::scoped_lock lock(workerMutex);
            toJoin.swap(workers);
        }
        for (auto &t : toJoin) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    std::string baseUrl() const
    {
        return "http://127.0.0.1:" + std::to_string(port);
    }

    static void sendAll(int fd, std::string_view data)
    {
        size_t off = 0;
        while (off < data.size()) {
            const ssize_t n = ::send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
            if (n > 0) {
                off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) {
                continue;
            }
            return;
        }
    }

    static bool readRequest(int fd, IncomingRequest &out)
    {
        std::string raw;
        char buf[4096];
        size_t headerEnd = std::string::npos;

        while (headerEnd == std::string::npos) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                return false;
            }
            raw.append(buf, static_cast<size_t>(n));
            headerEnd = raw.find("\r\n\r\n");
            if (raw.size() > 1024 * 1024) {
                return false;
            }
        }

        const std::string headerBlock = raw.substr(0, headerEnd);
        size_t bodyStart = headerEnd + 4;
        std::istringstream iss(headerBlock);
        std::string requestLine;
        std::getline(iss, requestLine);
        if (!requestLine.empty() && requestLine.back() == '\r') {
            requestLine.pop_back();
        }

        {
            std::istringstream ls(requestLine);
            ls >> out.method >> out.target;
        }

        size_t contentLength = 0;
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                std::string name(trim(std::string_view(line).substr(0, colon)));
                std::string val(trim(std::string_view(line).substr(colon + 1)));
                if (toLowerAscii(name) == "content-length") {
                    contentLength = static_cast<size_t>(std::stoull(val));
                }
                out.headers.push_back(HttpHeader{std::move(name), std::move(val)});
            }
        }

        out.body = raw.substr(bodyStart);
        while (out.body.size() < contentLength) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            out.body.append(buf, static_cast<size_t>(n));
        }
        if (out.body.size() > contentLength) {
            out.body.resize(contentLength);
        }
        return true;
    }

    void serveLoop()
    {
        while (!stopFlag.load()) {
            pollfd pfd{listenFd, POLLIN, 0};
            const int rc = ::poll(&pfd, 1, 50);
            if (rc <= 0) {
                continue;
            }
            const int clientFd = ::accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
            if (clientFd < 0) {
                continue;
            }
            std::scoped_lock lock(workerMutex);
            workers.emplace_back([this, clientFd]() {
                IncomingRequest req;
                if (readRequest(clientFd, req)) {
                    handler(req, clientFd);
                }
                ::shutdown(clientFd, SHUT_WR);
                ::close(clientFd);
            });
        }
    }
};

void testHttpClient()
{
    // Build a deterministic 256 KiB payload for streaming pause/resume verification.
    std::string streamPayload(256 * 1024, '\0');
    for (size_t i = 0; i < streamPayload.size(); ++i) {
        streamPayload[i] = static_cast<char>('A' + (i % 26));
    }

    // Secondary server on another port (different origin) for redirect tests.
    LocalHttpServer otherOriginServer([](const LocalHttpServer::IncomingRequest &req, int fd) {
        bool sawAuth = false;
        for (const auto &h : req.headers) {
            if (toLowerAscii(h.name) == "authorization") {
                sawAuth = true;
            }
        }
        const std::string body = sawAuth ? "AUTH_LEAKED" : "CROSS_ORIGIN_OK";
        const std::string resp =
            "HTTP/1.1 200 OK\r\n"
            "Content-Length: " + std::to_string(body.size()) + "\r\n"
            "Connection: close\r\n\r\n" + body;
        LocalHttpServer::sendAll(fd, resp);
    });

    const std::string otherTargetUrl = otherOriginServer.baseUrl() + "/cross";

    LocalHttpServer server([&](const LocalHttpServer::IncomingRequest &req, int fd) {
        if (req.target == "/get") {
            const std::string body = "hello-get";
            const std::string resp =
                "HTTP/1.1 200 OK\r\n"
                "X-Test-Header: value-123\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            LocalHttpServer::sendAll(fd, resp);
        } else if (req.target == "/post") {
            std::string customHdr;
            for (const auto &h : req.headers) {
                if (toLowerAscii(h.name) == "x-client-tag") {
                    customHdr = h.value;
                }
            }
            const std::string body = req.method + "|" + customHdr + "|" + req.body;
            const std::string resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Length: " + std::to_string(body.size()) + "\r\n"
                "Connection: close\r\n\r\n" + body;
            LocalHttpServer::sendAll(fd, resp);
        } else if (req.target == "/redir-same") {
            const std::string resp =
                "HTTP/1.1 302 Found\r\n"
                "Location: /get\r\n"
                "Content-Length: 4\r\n"
                "Connection: close\r\n\r\nskip";
            LocalHttpServer::sendAll(fd, resp);
        } else if (req.target == "/redir-cross") {
            const std::string resp =
                "HTTP/1.1 302 Found\r\n"
                "Location: " + otherTargetUrl + "\r\n"
                "Content-Length: 4\r\n"
                "Connection: close\r\n\r\nskip";
            LocalHttpServer::sendAll(fd, resp);
        } else if (req.target == "/redir-file") {
            const std::string resp =
                "HTTP/1.1 302 Found\r\n"
                "Location: file:///etc/passwd\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            LocalHttpServer::sendAll(fd, resp);
        } else if (req.target == "/stream") {
            const std::string hdr =
                "HTTP/1.1 200 OK\r\n"
                "X-Stream: yes\r\n"
                "Content-Length: " + std::to_string(streamPayload.size()) + "\r\n"
                "Connection: close\r\n\r\n";
            LocalHttpServer::sendAll(fd, hdr);
            // Send in 16 KiB chunks.
            for (size_t off = 0; off < streamPayload.size(); off += 16384) {
                const size_t n = std::min<size_t>(16384, streamPayload.size() - off);
                LocalHttpServer::sendAll(fd, std::string_view(streamPayload.data() + off, n));
            }
        } else if (req.target == "/slow") {
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            const std::string resp =
                "HTTP/1.1 200 OK\r\n"
                "Content-Length: 4\r\n"
                "Connection: close\r\n\r\nlate";
            LocalHttpServer::sendAll(fd, resp);
        } else if (req.target == "/drip") {
            const std::string hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Length: 1000000\r\n"
                "Connection: close\r\n\r\n";
            LocalHttpServer::sendAll(fd, hdr);
            for (int i = 0; i < 40; ++i) {
                const char block[1024] = {'x'};
                if (::send(fd, block, sizeof(block), MSG_NOSIGNAL) <= 0) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } else {
            const std::string resp = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            LocalHttpServer::sendAll(fd, resp);
        }
    });

    EventLoop loop;
    HttpClient client(loop);

    auto runOne = [&](HttpRequest req) -> HttpResponse {
        HttpResponse out;
        client.send(std::move(req), [&](HttpResponse resp) {
            out = std::move(resp);
            loop.quit();
        });
        loop.run();
        return out;
    };

    // GET test.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/get";
        const auto resp = runOne(std::move(req));
        CHECK_MSG(resp.ok(), resp.error);
        CHECK(resp.statusCode == 200);
        CHECK(resp.bodyAsStringView() == "hello-get");
        CHECK(resp.header("x-test-header").value_or("") == "value-123");
    }

    // POST test with body and custom header.
    {
        HttpRequest req;
        req.method = "POST";
        req.url = server.baseUrl() + "/post";
        req.headers.push_back({"X-Client-Tag", "wave0a"});
        const std::string payload = "payload-bytes-123";
        req.body.assign(payload.begin(), payload.end());
        const auto resp = runOne(std::move(req));
        CHECK_MSG(resp.ok(), resp.error);
        CHECK(resp.bodyAsStringView() == "POST|wave0a|payload-bytes-123");
    }

    // RedirectPolicy::None returns 302 without following.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/redir-same";
        req.redirectPolicy = RedirectPolicy::None;
        const auto resp = runOne(std::move(req));
        CHECK(resp.transportOk());
        CHECK(resp.statusCode == 302);
        CHECK(resp.bodyAsStringView() == "skip");
    }

    // RedirectPolicy::SameOrigin follows same-origin redirect.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/redir-same";
        req.redirectPolicy = RedirectPolicy::SameOrigin;
        const auto resp = runOne(std::move(req));
        CHECK_MSG(resp.ok(), resp.error);
        CHECK(resp.statusCode == 200);
        CHECK(resp.bodyAsStringView() == "hello-get");
    }

    // RedirectPolicy::SameOrigin blocks cross-origin redirect.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/redir-cross";
        req.redirectPolicy = RedirectPolicy::SameOrigin;
        const auto resp = runOne(std::move(req));
        CHECK(!resp.ok());
        CHECK(!resp.error.empty());
        CHECK(resp.statusCode == 302);
    }

    // RedirectPolicy::Safe follows cross-origin redirect and strips Authorization header.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/redir-cross";
        req.redirectPolicy = RedirectPolicy::Safe;
        req.headers.push_back({"Authorization", "Bearer top-secret"});
        const auto resp = runOne(std::move(req));
        CHECK_MSG(resp.ok(), resp.error);
        CHECK(resp.statusCode == 200);
        CHECK(resp.bodyAsStringView() == "CROSS_ORIGIN_OK");
    }

    // RedirectPolicy::Safe blocks disallowed scheme (file://).
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/redir-file";
        req.redirectPolicy = RedirectPolicy::Safe;
        const auto resp = runOne(std::move(req));
        CHECK(!resp.ok());
        CHECK(!resp.error.empty());
    }

    // maxResponseBytes cap enforced in buffered mode.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/stream";
        req.maxResponseBytes = 1024;
        const auto resp = runOne(std::move(req));
        CHECK(!resp.ok());
        CHECK(!resp.error.empty());
    }

    // Streaming pause / resume test: pause after first chunk, confirm zero
    // chunks arrive during pause window, resume, and verify exact byte integrity.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/stream";
        std::string collected;
        collected.reserve(streamPayload.size());
        bool headersSeen = false;
        bool pausedOnce = false;
        bool pausedWindowActive = false;
        bool chunkArrivedWhilePaused = false;
        HttpResponse finalResp;
        HttpClient::RequestId reqId = 0;

        reqId = client.sendStream(
            std::move(req),
            [&](int code, const std::vector<HttpHeader> &hdrs) {
                headersSeen = (code == 200);
                for (const auto &h : hdrs) {
                    if (toLowerAscii(h.name) == "x-stream" && h.value == "yes") {
                        headersSeen = true;
                    }
                }
            },
            [&](std::span<const uint8_t> chunk) -> ChunkAction {
                if (pausedWindowActive) {
                    chunkArrivedWhilePaused = true;
                }
                collected.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
                if (!pausedOnce) {
                    pausedOnce = true;
                    pausedWindowActive = true;
                    loop.scheduleAfter(std::chrono::milliseconds(60), [&]() {
                        pausedWindowActive = false;
                        client.resume(reqId);
                    });
                    return ChunkAction::Pause;
                }
                return ChunkAction::Continue;
            },
            [&](HttpResponse resp) {
                finalResp = std::move(resp);
                loop.quit();
            });
        loop.run();

        CHECK(headersSeen);
        CHECK(pausedOnce);
        CHECK(!chunkArrivedWhilePaused);
        CHECK_MSG(finalResp.ok(), finalResp.error);
        CHECK(collected.size() == streamPayload.size());
        CHECK(collected == streamPayload);
    }

    // Mid-flight cancel on drip stream.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/drip";
        HttpResponse cancelResp;
        HttpClient::RequestId reqId = 0;
        bool cancelledSent = false;

        reqId = client.sendStream(
            std::move(req),
            {},
            [&](std::span<const uint8_t>) -> ChunkAction {
                if (!cancelledSent) {
                    cancelledSent = true;
                    client.cancel(reqId);
                }
                return ChunkAction::Continue;
            },
            [&](HttpResponse resp) {
                cancelResp = std::move(resp);
                loop.quit();
            });
        loop.run();

        CHECK(cancelledSent);
        CHECK(cancelResp.cancelled);
        CHECK(!cancelResp.ok());
    }

    // Timeout test.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/slow";
        req.timeout = std::chrono::milliseconds(150);
        const auto resp = runOne(std::move(req));
        CHECK(resp.timedOut);
        CHECK(resp.curlErrorCode != 0);
        CHECK(!resp.ok());
    }

    // beforeStart gate returns false -> aborted before opening network connection.
    {
        HttpRequest req;
        req.url = server.baseUrl() + "/get";
        req.beforeStart = []() { return false; };
        const auto resp = runOne(std::move(req));
        CHECK(resp.cancelled);
        CHECK(!resp.ok());
    }

    // bypassProxy ignores http_proxy env var.
    {
        const char *oldProxy = std::getenv("http_proxy");
        const std::string savedProxy = oldProxy ? std::string(oldProxy) : std::string();
        const bool hadProxy = (oldProxy != nullptr);
        ::setenv("http_proxy", "http://127.0.0.1:1", 1);

        HttpRequest req;
        req.url = server.baseUrl() + "/get";
        req.bypassProxy = true;
        req.http1Only = true;
        const auto resp = runOne(std::move(req));

        if (hadProxy) {
            ::setenv("http_proxy", savedProxy.c_str(), 1);
        } else {
            ::unsetenv("http_proxy");
        }
        CHECK_MSG(resp.ok(), resp.error);
        CHECK(resp.bodyAsStringView() == "hello-get");
        CHECK(findHttpHeader(resp.headers, "x-test-header").value_or("") == "value-123");
    }

    // BackgroundHttpClient send + cancel + clean shutdown.
    {
        BackgroundHttpClient bg("mzt-test-bg");
        std::promise<HttpResponse> p;
        auto fut = p.get_future();
        HttpRequest req;
        req.url = server.baseUrl() + "/get";
        const auto id = bg.send(std::move(req), [&](HttpResponse resp) {
            p.set_value(std::move(resp));
        });
        CHECK(id != 0);
        CHECK(fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        const auto resp = fut.get();
        CHECK_MSG(resp.ok(), resp.error);
        CHECK(resp.bodyAsStringView() == "hello-get");

        // Cancel an in-flight drip request on BackgroundHttpClient.
        std::promise<HttpResponse> cp;
        auto cfut = cp.get_future();
        HttpRequest slowReq;
        slowReq.url = server.baseUrl() + "/slow";
        const auto slowId = bg.send(std::move(slowReq), [&](HttpResponse cancelHttpResp) {
            cp.set_value(std::move(cancelHttpResp));
        });
        CHECK(slowId != 0);
        bg.cancel(slowId);
        CHECK(cfut.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
        const auto cancelResp = cfut.get();
        CHECK(cancelResp.cancelled);

        bg.shutdown();
        HttpRequest afterShutdownReq;
        afterShutdownReq.url = server.baseUrl() + "/get";
        CHECK(bg.send(std::move(afterShutdownReq), {}) == 0);
    }

    // redactUrl tests.
    {
        const std::string raw =
            "https://alice:hunter2@api.example.com/v1/scrobble?method=track.scrobble&api_key=abc123&sk=sess999&sig=deadbeef&token=tok1&key=k1&auth=a1&password=p1&secret=s1&format=json#frag";
        const std::string safe = redactUrl(raw);
        CHECK(safe.find("hunter2") == std::string::npos);
        CHECK(safe.find("abc123") == std::string::npos);
        CHECK(safe.find("sess999") == std::string::npos);
        CHECK(safe.find("deadbeef") == std::string::npos);
        CHECK(safe.find("tok1") == std::string::npos);
        CHECK(safe.find("k1") == std::string::npos);
        CHECK(safe.find("a1") == std::string::npos);
        CHECK(safe.find("p1") == std::string::npos);
        CHECK(safe.find("s1") == std::string::npos);
        CHECK(safe.find("method=track.scrobble") != std::string::npos);
        CHECK(safe.find("format=json#frag") != std::string::npos);
        CHECK(safe.find("api_key=[redacted]") != std::string::npos);
        CHECK(safe.find("alice:[redacted]@api.example.com") != std::string::npos);
    }
}

// Cancelling a transfer from the callback of another one has to end it at once,
// not when its server next sends something.
void testHttpCancelFromCallbackOfOtherTransfer()
{
    std::atomic<bool> release{false};
    LocalHttpServer server([&](const LocalHttpServer::IncomingRequest &req, int fd) {
        if (req.target == "/silent") {
            for (int i = 0; i < 300 && !release.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        LocalHttpServer::sendAll(fd, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
    });

    EventLoop loop;
    HttpClient client(loop);
    std::optional<HttpResponse> silent;
    std::optional<HttpResponse> talking;
    const auto done = [&]() {
        if (silent && talking) {
            loop.quit();
        }
    };

    HttpRequest silentRequest;
    silentRequest.url = server.baseUrl() + "/silent";
    silentRequest.bypassProxy = true;
    const auto silentId = client.send(std::move(silentRequest), [&](HttpResponse response) {
        silent = std::move(response);
        done();
    });
    HttpRequest talkingRequest;
    talkingRequest.url = server.baseUrl() + "/talking";
    talkingRequest.bypassProxy = true;
    client.sendStream(
        std::move(talkingRequest),
        {},
        [&](std::span<const uint8_t>) {
            client.cancel(silentId);
            return ChunkAction::Continue;
        },
        [&](HttpResponse response) {
            talking = std::move(response);
            done();
        });
    loop.scheduleAfter(std::chrono::milliseconds(1000), [&]() { loop.quit(); });
    loop.run();
    release.store(true);

    CHECK(talking.has_value() && talking->ok());
    CHECK_MSG(silent.has_value(), "the cancelled request was still waiting after a second");
    CHECK(silent->cancelled);
    CHECK(client.activeCount() == 0);
}

// ---------------------------------------------------------------------------
// 5. Process tests
// ---------------------------------------------------------------------------

void testProcess()
{
    // Large (>256 KiB) concurrent stdout + stderr without deadlock.
    {
        ProcessSpec spec;
        spec.executable = "python3";
        spec.args = {
            "-c",
            "import sys\n"
            "chunk_o = 'O' * 4096\n"
            "chunk_e = 'E' * 4096\n"
            "for _ in range(80):\n"
            "    sys.stdout.write(chunk_o); sys.stdout.flush()\n"
            "    sys.stderr.write(chunk_e); sys.stderr.flush()\n"
        };
        const auto res = runSync(spec, std::chrono::milliseconds(10000));
        CHECK_MSG(res.ok(), res.error);
        CHECK(res.stdoutData.size() == 80u * 4096u);
        CHECK(res.stderrData.size() == 80u * 4096u);
        CHECK(!res.stdoutTruncated);
        CHECK(!res.stderrTruncated);
    }

    // Stdin piping.
    {
        ProcessSpec spec;
        spec.executable = "cat";
        const std::string input = "stdin-roundtrip-line\nsecond-line\n";
        const auto res = runSync(spec, std::chrono::milliseconds(5000), input);
        CHECK_MSG(res.ok(), res.error);
        CHECK(res.stdoutData == input);
    }

    // Environment isolation.
    {
        ProcessSpec spec;
        spec.executable = "/usr/bin/env";
        spec.inheritEnvironment = false;
        spec.env = {{"MZT_ONLY_KEY", "isolated_value"}};
        const auto res = runSync(spec, std::chrono::milliseconds(5000));
        CHECK_MSG(res.ok(), res.error);
        CHECK(trim(res.stdoutData) == "MZT_ONLY_KEY=isolated_value");
    }

    // Timeout + process-group kill verifies grandchild is terminated too.
    {
        TempDir tmp;
        const auto pidFile = tmp.path / "grandchild.pid";
        ProcessSpec spec;
        spec.executable = "/bin/sh";
        spec.args = {
            "-c",
            "sleep 30 & echo $! > \"" + pidFile.string() + "\"; wait"
        };
        spec.newProcessGroup = true;
        const auto res = runSync(spec, std::chrono::milliseconds(250));
        CHECK(res.timedOut);

        auto pidText = readFileText(pidFile);
        CHECK_MSG(pidText.has_value(), pidText.has_value() ? "" : pidText.error());
        const pid_t grandchildPid = static_cast<pid_t>(std::stol(std::string(trim(*pidText))));
        CHECK(grandchildPid > 0);

        // Give the kernel a few milliseconds to finish reaping/signaling the grandchild.
        bool grandchildDead = false;
        for (int i = 0; i < 40; ++i) {
            if (::kill(grandchildPid, 0) != 0 && errno == ESRCH) {
                grandchildDead = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(grandchildDead);
    }

    // AsyncProcess integrated with EventLoop.
    {
        EventLoop loop;
        ProcessSpec spec;
        spec.executable = "/bin/sh";
        spec.args = {"-c", "read line; echo \"out:$line\"; echo \"err:$line\" >&2"};

        std::string outBuf;
        std::string errBuf;
        int exitCode = -1;
        int termSig = -1;

        AsyncProcess::Callbacks cbs;
        cbs.onStdout = [&](std::span<const uint8_t> chunk) {
            outBuf.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
        };
        cbs.onStderr = [&](std::span<const uint8_t> chunk) {
            errBuf.append(reinterpret_cast<const char *>(chunk.data()), chunk.size());
        };
        cbs.onExit = [&](int code, int sig) {
            exitCode = code;
            termSig = sig;
            loop.quit();
        };

        auto procRes = AsyncProcess::start(loop, spec, std::move(cbs));
        CHECK_MSG(procRes.has_value(), procRes.has_value() ? "" : procRes.error());
        auto proc = std::move(*procRes);
        CHECK(proc->isRunning());
        CHECK(proc->writeStdin("hello-async\n"));
        proc->closeStdin();

        loop.run();

        CHECK(!proc->isRunning());
        CHECK(exitCode == 0);
        CHECK(termSig == 0);
        CHECK(trim(outBuf) == "out:hello-async");
        CHECK(trim(errBuf) == "err:hello-async");
    }
}

// ---------------------------------------------------------------------------
// 6. Json tests
// ---------------------------------------------------------------------------

// Reports whether pid is gone. A zombie waiting for its new parent counts too.
bool processEnds(pid_t pid, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    do {
        const auto stat = readFileText("/proc/" + std::to_string(pid) + "/stat", 4096);
        const size_t paren = stat ? stat->rfind(')') : std::string::npos;
        if (paren == std::string::npos || paren + 2 >= stat->size() || (*stat)[paren + 2] == 'Z') {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}

// Stopping a helper has to stop what the helper started, even when that ignores
// SIGTERM and the helper itself does not.
void testProcessStopEndsWholeGroup()
{
    ProcessSpec spec;
    spec.executable = "/bin/sh";
    spec.args = {"-c", "(trap '' TERM; exec sleep 60) >/dev/null 2>&1 & echo $!; exec sleep 60"};

    const auto timedOut = runSync(spec, std::chrono::milliseconds(400));
    CHECK(timedOut.timedOut);
    CHECK(timedOut.termSignal == SIGTERM);
    const pid_t first = static_cast<pid_t>(std::atoi(timedOut.stdoutData.c_str()));
    CHECK(first > 0);
    const bool firstEnded = processEnds(first, std::chrono::milliseconds(1000));
    if (!firstEnded) {
        ::kill(first, SIGKILL);
    }

    EventLoop loop;
    std::string output;
    int exitSignal = 0;
    std::unique_ptr<AsyncProcess> process;
    AsyncProcess::Callbacks callbacks;
    callbacks.onStdout = [&](std::span<const uint8_t> data) {
        output.append(reinterpret_cast<const char *>(data.data()), data.size());
        // The child sets its trap right after this line. Give it the time.
        loop.scheduleAfter(std::chrono::milliseconds(200), [&]() { process->terminate(); });
    };
    callbacks.onExit = [&](int, int signal) {
        exitSignal = signal;
        loop.quit();
    };
    auto started = AsyncProcess::start(loop, spec, std::move(callbacks));
    CHECK_MSG(started.has_value(), started.error());
    process = std::move(*started);
    loop.run();
    process.reset();
    CHECK(exitSignal == SIGTERM);
    const pid_t second = static_cast<pid_t>(std::atoi(output.c_str()));
    CHECK(second > 0);
    const bool secondEnded = processEnds(second, std::chrono::milliseconds(1000));
    if (!secondEnded) {
        ::kill(second, SIGKILL);
    }

    CHECK_MSG(firstEnded, "runSync left a process of the group running");
    CHECK_MSG(secondEnded, "AsyncProcess left a process of the group running");
}

void testJson()
{
    auto parsed = parseJson(R"({"name":"muzaiten","count":42,"ratio":3.5,"ok":true,"nested":{"k":"v"},"arr":[1,2,3]})");
    CHECK(parsed.has_value());
    CHECK(getString(*parsed, "name") == "muzaiten");
    CHECK(getString(*parsed, "missing", "fallback") == "fallback");
    CHECK(getInt64(*parsed, "count") == 42);
    CHECK(!getInt64((*parsed)["ok"]).has_value());
    CHECK(!getInt64((*parsed)["ratio"]).has_value());
    CHECK(getDouble(*parsed, "ratio") == 3.5);
    CHECK(getDouble(*parsed, "count") == 42.0);
    CHECK(getBool(*parsed, "ok") == true);
    CHECK(getObject(*parsed, "nested") != nullptr);
    CHECK(getString(*getObject(*parsed, "nested"), "k") == "v");
    CHECK(getArray(*parsed, "arr") != nullptr);
    CHECK(getArray(*parsed, "arr")->size() == 3);

    // Invalid JSON returns unexpected without throwing.
    auto bad = parseJson("{not valid json");
    CHECK(!bad.has_value());
    CHECK(!parseJson("").has_value());

    // Size cap enforced (custom and default 32 MiB constant check).
    auto tooBig = parseJson(R"({"a":"1234567890"})", 8);
    CHECK(!tooBig.has_value());
    CHECK(kDefaultMaxJsonBytes == 32u * 1024u * 1024u);
    CHECK(kDefaultMaxJsonDepth == 1024u);

    // Compact dump round-trip.
    const std::string dumped = dumpJson(*parsed);
    CHECK(parseJson(dumped).has_value());

    // Golden canonical byte parity: primitives, integers, doubles, non-finite floats.
    CHECK(dumpJson(Json::object()) == "{}");
    CHECK(dumpJson(Json::array()) == "[]");
    CHECK(dumpJson(Json(nullptr)) == "null");
    CHECK(dumpJson(Json(true)) == "true");
    CHECK(dumpJson(Json(false)) == "false");
    CHECK(dumpJson(Json(0)) == "0");
    CHECK(dumpJson(Json(-1)) == "-1");
    CHECK(dumpJson(Json(std::numeric_limits<std::int64_t>::min())) == "-9223372036854775808");
    CHECK(dumpJson(Json(std::numeric_limits<std::int64_t>::max())) == "9223372036854775807");
    CHECK(dumpJson(Json(std::numeric_limits<std::uint64_t>::max())) == "18446744073709551615");
    CHECK(dumpJson(Json(0.0)) == "0.0");
    CHECK(dumpJson(Json(-0.0)) == "-0.0");
    CHECK(dumpJson(Json(1.0)) == "1.0");
    CHECK(dumpJson(Json(-1.0)) == "-1.0");
    CHECK(dumpJson(Json(1.5)) == "1.5");
    CHECK(dumpJson(Json(100000.0)) == "100000.0");
    CHECK(dumpJson(Json(1e14)) == "100000000000000.0");
    CHECK(dumpJson(Json(1e15)) == "1e+15");
    CHECK(dumpJson(Json(1e16)) == "1e+16");
    CHECK(dumpJson(Json(0.0001)) == "0.0001");
    CHECK(dumpJson(Json(1e-5)) == "1e-05");
    CHECK(dumpJson(Json(1e-10)) == "1e-10");
    CHECK(dumpJson(Json(1e20)) == "1e+20");
    CHECK(dumpJson(Json(std::numeric_limits<double>::quiet_NaN())) == "null");
    CHECK(dumpJson(Json(std::numeric_limits<double>::infinity())) == "null");
    CHECK(dumpJson(Json(-std::numeric_limits<double>::infinity())) == "null");

    // Signed/unsigned integer boundary & cross-type equality (no wraparound).
    {
        const Json maxSigned(std::numeric_limits<std::int64_t>::max());
        const Json overSigned(static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1u);
        const Json maxUnsigned(std::numeric_limits<std::uint64_t>::max());
        const Json negOne(std::int64_t{-1});

        CHECK(getInt64(maxSigned) == std::numeric_limits<std::int64_t>::max());
        CHECK(!getInt64(overSigned).has_value());
        CHECK(!getInt64(maxUnsigned).has_value());
        CHECK(maxUnsigned.is_number_unsigned());
        CHECK(maxUnsigned.is_number_integer());
        CHECK(maxUnsigned.get<std::uint64_t>() == std::numeric_limits<std::uint64_t>::max());
        CHECK(Json(std::int64_t{42}) == Json(std::uint64_t{42}));
        CHECK(Json(std::int64_t{42}) == Json(42.0));
        CHECK(Json(std::uint64_t{42}) == Json(42.0));
        CHECK(negOne != maxUnsigned);

        auto parsedNums = parseJson("[0,-1,1,9223372036854775807,-9223372036854775808,18446744073709551615,0.0,1.0]");
        CHECK(parsedNums.has_value());
        CHECK((*parsedNums)[0].is_number_integer() && (*parsedNums)[0].is_number_unsigned());
        CHECK((*parsedNums)[1].is_number_integer() && !(*parsedNums)[1].is_number_unsigned());
        CHECK((*parsedNums)[3].is_number_integer() && getInt64((*parsedNums)[3]) == std::numeric_limits<std::int64_t>::max());
        CHECK((*parsedNums)[4].is_number_integer() && getInt64((*parsedNums)[4]) == std::numeric_limits<std::int64_t>::min());
        CHECK((*parsedNums)[5].is_number_unsigned() && !getInt64((*parsedNums)[5]).has_value());
        CHECK((*parsedNums)[5].get<std::uint64_t>() == std::numeric_limits<std::uint64_t>::max());
        CHECK((*parsedNums)[6].is_number_float() && dumpJson((*parsedNums)[6]) == "0.0");
        CHECK((*parsedNums)[7].is_number_float() && dumpJson((*parsedNums)[7]) == "1.0");
    }

    // Golden canonical escaping (forward slash NOT escaped; controls use lowercase \u00xx).
    {
        std::string esc = std::string("\"\\/\b\f\n\r\t") + std::string("\x00\x01\x1f", 3);
        CHECK(dumpJson(Json(esc)) == R"("\"\\/\b\f\n\r\t\u0000\u0001\u001f")");
    }

    // Golden canonical UTF-8 replacement (maximal subpart U+FFFD parity).
    {
        const std::string rep = "\xEF\xBF\xBD";
        CHECK(dumpJson(Json(std::string("\x80", 1))) == "\"" + rep + "\"");
        CHECK(dumpJson(Json(std::string("a\xFF" "b", 3))) == "\"a" + rep + "b\"");
        CHECK(dumpJson(Json(std::string("\xC0\xAF", 2))) == "\"" + rep + rep + "\"");
        CHECK(dumpJson(Json(std::string("\xED\xA0\x80", 3))) == "\"" + rep + rep + rep + "\"");
        CHECK(dumpJson(Json(std::string("\xE2\x82", 2))) == "\"" + rep + "\"");
        CHECK(dumpJson(Json(std::string("\xE2\x82" "x", 3))) == "\"" + rep + "x\"");
        CHECK(dumpJson(Json(std::string("\xF0\x9F\x8E", 3))) == "\"" + rep + "\"");
        CHECK(dumpJson(Json(std::string("\xF0\x9F\x8E" "a", 4))) == "\"" + rep + "a\"");
        CHECK(dumpJson(Json(std::string("\xF4\x90\x80\x80", 4))) == "\"" + rep + rep + rep + rep + "\"");
        CHECK(dumpJson(Json(std::string("\xF0\x80\x80\x80", 4))) == "\"" + rep + rep + rep + rep + "\"");
        CHECK(dumpJson(Json(std::string("\xED\x9F\xBF", 3))) == "\"\xED\x9F\xBF\"");
        CHECK(dumpJson(Json(std::string("\xEE\x80\x80", 3))) == "\"\xEE\x80\x80\"");
        const std::string goodUtf8("caf\xC3\xA9 \xE9\x9F\xB3 \xF0\x9F\x8E\xB5");
        CHECK(dumpJson(Json(goodUtf8)) == "\"" + goodUtf8 + "\"");
    }

    // Golden canonical key ordering (UTF-8 byte order) & indented formatting.
    {
        Json sorted{{"b", 1}, {"a", 2}, {"\xC3\xA9", 3}, {"Z", 4}, {"", 5}};
        CHECK(dumpJson(sorted) == "{\"\":5,\"Z\":4,\"a\":2,\"b\":1,\"\xC3\xA9\":3}");

        Json nested{{"z", Json::array({1, 2, Json::object(), Json::array()})}, {"a", Json{{"k", "v"}}}};
        const std::string expectedIndent2 =
            "{\n"
            "  \"a\": {\n"
            "    \"k\": \"v\"\n"
            "  },\n"
            "  \"z\": [\n"
            "    1,\n"
            "    2,\n"
            "    {},\n"
            "    []\n"
            "  ]\n"
            "}";
        const std::string expectedIndent0 =
            "{\n"
            "\"a\": {\n"
            "\"k\": \"v\"\n"
            "},\n"
            "\"z\": [\n"
            "1,\n"
            "2,\n"
            "{},\n"
            "[]\n"
            "]\n"
            "}";
        CHECK(dumpJson(nested, 2) == expectedIndent2);
        CHECK(dumpJson(nested, 0) == expectedIndent0);
    }

    // Duplicate keys on parse: last key wins.
    {
        auto dup = parseJson(R"({"a":1,"b":2,"a":3,"b":4,"a":5})");
        CHECK(dup.has_value());
        CHECK(dumpJson(*dup) == R"({"a":5,"b":4})");

        // Strict parser rejects invalid UTF-8 bytes in input.
        CHECK(!parseJson(std::string("{\"k\":\"\xFF\"}")).has_value());
    }

    // Flat-vector extract() and key rename (before/after source key, with and without reallocation).
    {
        Json obj = Json::object();
        obj.reserve(16);
        obj["m_key"] = Json{{"payload", std::string(64, 'M')}, {"id", 1}};
        obj["p_key"] = Json{{"payload", std::string(64, 'P')}, {"id", 2}};

        // Rename to lexicographically smaller key without reallocation.
        auto movedBefore = obj.extract("m_key");
        CHECK(movedBefore.has_value());
        CHECK(!obj.contains("m_key"));
        obj["a_key"] = std::move(*movedBefore);
        CHECK(getString(obj["a_key"], "payload") == std::string(64, 'M'));

        // Rename to lexicographically larger key without reallocation.
        auto movedAfter = obj.extract("p_key");
        CHECK(movedAfter.has_value());
        CHECK(!obj.contains("p_key"));
        obj["z_key"] = std::move(*movedAfter);
        CHECK(getString(obj["z_key"], "payload") == std::string(64, 'P'));

        // Missing key and non-object extract return std::nullopt.
        CHECK(!obj.extract("missing").has_value());
        Json arr = Json::array({1, 2});
        CHECK(!arr.extract("0").has_value());

        // Stress key renames across repeated reallocations.
        Json growing = Json::object();
        for (int i = 0; i < 64; ++i) {
            const std::string oldKey = "k_" + std::to_string(100 + i);
            growing[oldKey] = Json{{"idx", i}, {"text", std::string(40, static_cast<char>('a' + (i % 26)))}};
        }
        for (int i = 0; i < 64; ++i) {
            const std::string oldKey = "k_" + std::to_string(100 + i);
            const std::string newKey = (i % 2 == 0)
                ? ("a_" + std::to_string(100 + i))
                : ("z_" + std::to_string(100 + i));
            auto extracted = growing.extract(oldKey);
            CHECK(extracted.has_value());
            growing[newKey] = std::move(*extracted);
            CHECK(!growing.contains(oldKey));
            CHECK(getInt(growing[newKey], "idx") == i);
            CHECK(getString(growing[newKey], "text") == std::string(40, static_cast<char>('a' + (i % 26))));
        }
        CHECK(growing.size() == 64);
    }

    // JsonWriter direct serialization and round-trip parity.
    {
        JsonWriter w;
        w.beginObject();
        w.field("arr", Json::array({1, "two", false, nullptr}));
        w.writeKey("empty_arr");
        w.beginArray();
        w.endArray();
        w.writeKey("empty_obj");
        w.beginObject();
        w.endObject();
        w.field("flt", 1.5);
        w.field("inf", std::numeric_limits<double>::infinity());
        w.field("neg", std::int64_t{-42});
        w.field("ok", true);
        w.field("u64", std::numeric_limits<std::uint64_t>::max());
        w.field("utf8_bad", std::string_view("x\xFFy", 3));
        w.endObject();

        const std::string streamed = std::move(w).take();
        auto reparsed = parseJson(streamed);
        CHECK_MSG(reparsed.has_value(), reparsed.has_value() ? "" : reparsed.error());
        CHECK(dumpJson(*reparsed) == streamed);
        CHECK(getInt64(*reparsed, "neg") == -42);
        CHECK((*reparsed)["u64"].get<std::uint64_t>() == std::numeric_limits<std::uint64_t>::max());
        CHECK((*reparsed)["inf"].is_null());
        CHECK(getString(*reparsed, "utf8_bad") == std::string("x\xEF\xBF\xBDy"));

        // Pretty JsonWriter matches Json::dump(2).
        JsonWriter pretty(2);
        pretty.beginObject();
        pretty.writeKey("a");
        pretty.beginArray();
        pretty.writeInt(1);
        pretty.writeDouble(0.0);
        pretty.endArray();
        pretty.endObject();
        const std::string prettyOut = std::move(pretty).take();
        CHECK(prettyOut == dumpJson(Json{{"a", Json::array({1, 0.0})}}, 2));
    }
}

// ---------------------------------------------------------------------------
// 7. Utf8 tests
// ---------------------------------------------------------------------------

void testUtf8()
{
    CHECK(isValidUtf8("hello world"));
    CHECK(isValidUtf8("caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E \xD0\x9F\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82 \xF0\x9F\x8E\xB5"));
    // Invalid: overlong NUL, UTF-16 surrogate U+D800, truncated 3-byte, >U+10FFFF.
    CHECK(!isValidUtf8(std::string_view("\xC0\x80", 2)));
    CHECK(!isValidUtf8(std::string_view("\xED\xA0\x80", 3)));
    CHECK(!isValidUtf8(std::string_view("\xE2\x82", 2)));
    CHECK(!isValidUtf8(std::string_view("\xF4\x90\x80\x80", 4)));

    // NFC normalization: decomposed "e" + combining acute -> precomposed "é".
    const std::string nfd = "cafe\xCC\x81";
    const std::string nfc = "caf\xC3\xA9";
    CHECK(normalizeNfc(nfd) == nfc);

    // Case folding: accented Latin, NFD preservation, German sharp s, Cyrillic, CJK.
    CHECK(caseFold("CAF\xC3\x89") == "caf\xC3\xA9");
    CHECK(caseFold("cafe\xCC\x81 jazz") == "cafe\xCC\x81 jazz");
    CHECK(caseFold("CAFE\xCC\x81 jazz") == "cafe\xCC\x81 jazz");
    CHECK(caseFold("Stra\xC3\x9F" "e") == "strasse");
    CHECK(caseFold("\xD0\x9F\xD0\xA0\xD0\x98\xD0\x92\xD0\x95\xD0\xA2") == "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82");
    CHECK(caseFold("\xE9\x9F\xB3\xE6\xA5\xBD") == "\xE9\x9F\xB3\xE6\xA5\xBD");

    CHECK(toLowerAscii("AbC-123") == "abc-123");
    CHECK(trim("  \t hello \r\n ") == "hello");
    CHECK(startsWith("muzaiten-native", "muzaiten"));
    CHECK(endsWith("muzaiten-native", "native"));

    const auto partsKeep = split("a,,b,", ',', true);
    CHECK(partsKeep.size() == 4 && partsKeep[0] == "a" && partsKeep[1].empty() && partsKeep[2] == "b" && partsKeep[3].empty());
    const auto partsSkip = split("a,,b,", ',', false);
    CHECK(partsSkip.size() == 2 && partsSkip[0] == "a" && partsSkip[1] == "b");

    CHECK(containsCaseInsensitive("Hello Muzaiten", "muzaiten"));
    CHECK(containsCaseInsensitive("Caf\xC3\xA9 del Mar", "CAFE\xCC\x81"));
    CHECK(containsCaseInsensitive("\xD0\x9C\xD1\x83\xD0\xB7\xD1\x8B\xD0\xBA\xD0\xB0", "\xD0\xBC\xD1\x83\xD0\xB7"));
    CHECK(!containsCaseInsensitive("Hello", "World"));
    CHECK(foldForContains("Hello") == "hello");
    CHECK(foldForContains("Cafe\xCC\x81") == foldForContains("CAF\xC3\x89"));
}

// A program killed while it creates a lock leaves an empty or partial record.
// It must not block the lock for good, whatever the setting for other computers.
void testLockFileRecoversUnfinishedRecord()
{
    TempDir temp;
    const auto path = temp.path / "unfinished.lock";
    const auto leave = [&](std::string_view record, std::chrono::seconds age) {
        CHECK(atomicWriteFile(path, record).has_value());
        std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - age);
    };
    const auto acquires = [&]() {
        LockFile lock(path);
        lock.setStaleLockTimeMs(0);
        return lock.tryLock();
    };
    for (const std::string_view record : {"", "4711\nmuzai"}) {
        leave(record, std::chrono::seconds(5));
        CHECK_MSG(!acquires(), "took a fresh record of " + std::to_string(record.size()) + " bytes");
        leave(record, std::chrono::seconds(60));
        CHECK_MSG(acquires(), "an old record of " + std::to_string(record.size()) + " bytes blocks the lock");
    }

    // A complete record of another computer stays protected at any age.
    leave("4711\nmuzaiten\nother-computer\nother-machine\nother-boot\n", std::chrono::hours(24));
    CHECK(!acquires());

    // So does an unfinished record that its creator still holds.
    leave("", std::chrono::seconds(60));
    const int held = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
    CHECK(held >= 0 && ::flock(held, LOCK_EX | LOCK_NB) == 0);
    const bool stolen = acquires();
    ::close(held);
    CHECK(!stolen);
}

// ---------------------------------------------------------------------------
// 8. Crypto tests
// ---------------------------------------------------------------------------

void testCrypto()
{
    // SHA-256 NIST test vectors.
    CHECK(sha256Hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(sha256Hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")
          == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    // MD5 RFC 1321 test vectors.
    CHECK(md5Hex("") == "d41d8cd98f00b204e9800998ecf8427e");
    CHECK(md5Hex("a") == "0cc175b9c0f1b6a831c399e269772661");
    CHECK(md5Hex("abc") == "900150983cd24fb0d6963f7d28e17f72");
    CHECK(md5Hex("message digest") == "f96b697d7cb7938d525a2f31aaf161d0");
    CHECK(md5Hex("abcdefghijklmnopqrstuvwxyz") == "c3fcd3d76192e4007dfb496cca67e13b");
    CHECK(md5Hex("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789")
          == "d174ab98d277d9f5a5611c2c9f419d9f");

    // Random bytes, hex, UUIDv4.
    CHECK(randomBytes(32).size() == 32);
    CHECK(randomHex(16).size() == 32);
    const std::string uuid1 = randomUuidV4();
    const std::string uuid2 = randomUuidV4();
    const std::regex uuidRegex("^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$");
    CHECK(std::regex_match(uuid1, uuidRegex));
    CHECK(std::regex_match(uuid2, uuidRegex));
    CHECK(uuid1 != uuid2);

    // Constant-time comparison.
    CHECK(constantTimeEquals("secret-token", "secret-token"));
    CHECK(!constantTimeEquals("secret-token", "secret-tokeN"));
    CHECK(!constantTimeEquals("short", "longer"));

    // LockedBuffer.
    auto buf = LockedBuffer::fromString("top-secret-key");
    CHECK(buf.has_value());
    CHECK(buf->size() == 14);
    CHECK(buf->asStringView() == "top-secret-key");
    LockedBuffer moved = std::move(*buf);
    CHECK(buf->empty());
    CHECK(moved.asStringView() == "top-secret-key");
    moved.reset();
    CHECK(moved.empty());
}

// ---------------------------------------------------------------------------
// 9. Fs tests
// ---------------------------------------------------------------------------

void testFs()
{
    TempDir tmp;

    // ensurePrivateDir enforces mode 0700 even if directory already exists with wider perms.
    const auto privDir = tmp.path / "nested" / "private";
    CHECK(ensureDir(privDir, 0755).has_value());
    ::chmod(privDir.c_str(), 0755);
    CHECK(ensurePrivateDir(privDir).has_value());
    struct stat st{};
    CHECK(::lstat(privDir.c_str(), &st) == 0);
    CHECK(S_ISDIR(st.st_mode));
    CHECK((st.st_mode & 0777) == 0700);

    // ensurePrivateDir rejects symlinks.
    const auto symlinkPath = tmp.path / "link-dir";
    std::filesystem::create_symlink(privDir, symlinkPath);
    CHECK(!ensurePrivateDir(symlinkPath).has_value());

    // atomicWriteFile + readFileText + replacement + no stray temp files.
    const auto targetFile = privDir / "state.json";
    CHECK(atomicWriteFile(targetFile, std::string_view("{\"v\":1}"), 0600).has_value());
    CHECK(::lstat(targetFile.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    auto read1 = readFileText(targetFile);
    CHECK(read1.has_value() && *read1 == "{\"v\":1}");

    CHECK(atomicWriteFile(targetFile, std::string_view("{\"v\":2,\"ok\":true}"), 0600).has_value());
    auto read2 = readFileText(targetFile);
    CHECK(read2.has_value() && *read2 == "{\"v\":2,\"ok\":true}");

    // Ensure no leftover temporary files in privDir.
    int entryCount = 0;
    for (const auto &entry : std::filesystem::directory_iterator(privDir)) {
        (void)entry;
        ++entryCount;
    }
    CHECK(entryCount == 1);

    // readFile rejects oversized files and directories.
    CHECK(!readFile(targetFile, 4).has_value());
    CHECK(!readFile(privDir).has_value());

    // XDG env overrides & relative-path rejection.
    struct EnvRestore {
        std::string key;
        std::optional<std::string> prev;
        explicit EnvRestore(const char *k)
            : key(k)
        {
            if (const char *v = std::getenv(k); v != nullptr) {
                prev = v;
            }
        }
        ~EnvRestore()
        {
            if (prev.has_value()) {
                ::setenv(key.c_str(), prev->c_str(), 1);
            } else {
                ::unsetenv(key.c_str());
            }
        }
    };

    EnvRestore rCfg("XDG_CONFIG_HOME");
    EnvRestore rData("XDG_DATA_HOME");
    EnvRestore rCache("XDG_CACHE_HOME");
    EnvRestore rState("XDG_STATE_HOME");
    EnvRestore rRun("XDG_RUNTIME_DIR");

    const auto xdgBase = tmp.path / "xdg";
    ::setenv("XDG_CONFIG_HOME", (xdgBase / "cfg").c_str(), 1);
    ::setenv("XDG_DATA_HOME", (xdgBase / "data").c_str(), 1);
    ::setenv("XDG_CACHE_HOME", (xdgBase / "cache").c_str(), 1);
    ::setenv("XDG_STATE_HOME", (xdgBase / "state").c_str(), 1);
    ::setenv("XDG_RUNTIME_DIR", (xdgBase / "run").c_str(), 1);

    CHECK(xdgConfigHome() == xdgBase / "cfg");
    CHECK(xdgDataHome() == xdgBase / "data");
    CHECK(xdgCacheHome() == xdgBase / "cache");
    CHECK(xdgStateHome() == xdgBase / "state");
    CHECK(xdgRuntimeDir() == xdgBase / "run");

    // Relative XDG_RUNTIME_DIR must be ignored.
    ::setenv("XDG_RUNTIME_DIR", "relative/path", 1);
    CHECK(xdgRuntimeDir().empty());
}

// ---------------------------------------------------------------------------
// 11. NetAddr tests
// ---------------------------------------------------------------------------

// Two programs that start together race to create the lock file. One of them has
// to win: the loser's look at the new file must not make the creator give up.
void testLockFileRaceHasOneWinner()
{
    TempDir temp;
    const auto path = temp.path / "race.lock";
    constexpr int kRounds = 10000;
    std::barrier start(2);
    std::barrier stop(2);
    std::atomic<int> winners{0};
    std::atomic<int> withoutWinner{0};
    std::atomic<int> withTwoWinners{0};

    const auto race = [&](bool judge) {
        for (int round = 0; round < kRounds; ++round) {
            LockFile lock(path);
            start.arrive_and_wait();
            if (lock.tryLock()) {
                winners.fetch_add(1);
            }
            stop.arrive_and_wait();
            if (judge) {
                const int count = winners.exchange(0);
                withoutWinner.fetch_add(count == 0 ? 1 : 0);
                withTwoWinners.fetch_add(count > 1 ? 1 : 0);
            }
            stop.arrive_and_wait();
        }
    };
    std::jthread rival([&]() { race(false); });
    race(true);
    rival.join();

    CHECK_MSG(withTwoWinners.load() == 0, std::to_string(withTwoWinners.load()));
    CHECK_MSG(withoutWinner.load() == 0, std::to_string(withoutWinner.load()) + " rounds without a winner");
}

void testNetAddr()
{
    // IPv4 literals & loopback
    CHECK(isIpLiteral("127.0.0.1"));
    CHECK(isLoopbackIp("127.0.0.1"));
    CHECK(isLoopbackIp("127.255.255.254"));
    CHECK(isPrivateOrNonPublicIp("127.0.0.1"));

    CHECK(isIpLiteral("8.8.8.8"));
    CHECK(!isLoopbackIp("8.8.8.8"));
    CHECK(!isPrivateOrNonPublicIp("8.8.8.8"));
    CHECK(!isPrivateOrNonPublicIp("1.1.1.1"));

    // Private/non-public IPv4 ranges
    CHECK(isPrivateOrNonPublicIp("0.0.0.0"));
    CHECK(isPrivateOrNonPublicIp("10.0.0.1"));
    CHECK(isPrivateOrNonPublicIp("100.64.0.1"));
    CHECK(isPrivateOrNonPublicIp("169.254.1.2"));
    CHECK(isPrivateOrNonPublicIp("172.16.0.1"));
    CHECK(isPrivateOrNonPublicIp("172.31.255.255"));
    CHECK(!isPrivateOrNonPublicIp("172.32.0.1"));
    CHECK(isPrivateOrNonPublicIp("192.168.1.1"));
    CHECK(isPrivateOrNonPublicIp("224.0.0.1"));
    CHECK(isPrivateOrNonPublicIp("255.255.255.255"));

    // IPv6 literals, brackets, zone IDs, and IPv4-mapped IPv6
    CHECK(isIpLiteral("::1"));
    CHECK(isIpLiteral("[::1]"));
    CHECK(isLoopbackIp("::1"));
    CHECK(isLoopbackIp("[::1]"));
    CHECK(isLoopbackIp("::1%lo"));
    CHECK(isLoopbackIp("[::1%lo]"));
    CHECK(isLoopbackIp("::ffff:127.0.0.1"));
    CHECK(isLoopbackIp("[::ffff:127.0.0.1]"));
    CHECK(isLoopbackIp("::ffff:127.0.1.9"));
    CHECK(!isLoopbackIp("::ffff:8.8.8.8"));
    CHECK(!isPrivateOrNonPublicIp("::ffff:8.8.8.8"));
    CHECK(isPrivateOrNonPublicIp("::ffff:10.0.0.1"));
    CHECK(isPrivateOrNonPublicIp("::"));
    CHECK(isPrivateOrNonPublicIp("fc00::1"));
    CHECK(isPrivateOrNonPublicIp("fd12:3456::1"));
    CHECK(isPrivateOrNonPublicIp("fe80::1%eth0"));
    CHECK(isPrivateOrNonPublicIp("ff02::1"));
    CHECK(isPrivateOrNonPublicIp("2001:db8::1"));
    CHECK(!isPrivateOrNonPublicIp("2606:4700:4700::1111"));

    // Hostnames and malformed inputs must be rejected
    CHECK(!isIpLiteral(""));
    CHECK(!isIpLiteral("localhost"));
    CHECK(!isLoopbackIp("localhost"));
    CHECK(!isIpLiteral("example.com"));
    CHECK(!isIpLiteral("[127.0.0.1]"));
    CHECK(!isIpLiteral("[::1"));
    CHECK(!isIpLiteral("::1]"));
    CHECK(!isIpLiteral("127.0.0.1:8080"));
    CHECK(!isIpLiteral("fe80::1%"));
    CHECK(!isIpLiteral(std::string_view("127.0.0.1\0x", 11)));
}

void testAtomicWriteOfLongestFileName()
{
    TempDir temp;
    const std::string name = std::string(250, 'n') + ".json";
    const auto path = temp.path / name;
    const auto written = atomicWriteFile(path, std::string_view("first"));
    CHECK_MSG(written.has_value(), written.error());
    CHECK(atomicWriteFile(path, std::string_view("second")).has_value());
    CHECK(readFileText(path).value_or("") == "second");
    size_t entries = 0;
    for ([[maybe_unused]] const auto &entry : std::filesystem::directory_iterator(temp.path)) {
        ++entries;
    }
    CHECK(entries == 1);
}

// ---------------------------------------------------------------------------
// 12. Sockets tests
// ---------------------------------------------------------------------------

void testSockets()
{
    TempDir tmp;
    const std::string sockPath = (tmp.path / "test.sock").string();

    // Missing Unix socket -> NotFound
    {
        UnixClientSocket client;
        CHECK(!client.connect(sockPath, 200));
        CHECK(client.lastError() == SocketError::NotFound);
    }

    // UnixServerSocket listens with 0600 permissions and handles echo
    UnixServerSocket unixServer;
    CHECK_MSG(unixServer.listen(sockPath, /*userOnly=*/true), unixServer.lastErrorString());
    {
        struct stat st {};
        CHECK(::lstat(sockPath.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == mode_t{0600});
    }

    std::jthread unixEcho([&]() {
        pollfd pfd{unixServer.fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 2000) <= 0) {
            return;
        }
        const int cfd = unixServer.acceptNonBlocking();
        if (cfd < 0) {
            return;
        }
        pollfd cpfd{cfd, POLLIN, 0};
        std::string buf;
        while (buf.find('\n') == std::string::npos && ::poll(&cpfd, 1, 2000) > 0) {
            char chunk[256];
            const ssize_t n = ::recv(cfd, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                break;
            }
            buf.append(chunk, static_cast<size_t>(n));
        }
        const std::string reply = "echo:" + buf;
        (void)::send(cfd, reply.data(), reply.size(), MSG_NOSIGNAL);
        ::close(cfd);
    });

    {
        UnixClientSocket client;
        CHECK_MSG(client.connect(sockPath, 2000), client.lastErrorString());
        CHECK(client.writeAll("hello-native\n", 2000));
        const auto line = client.readLine(4096, 2000);
        CHECK(line.has_value());
        CHECK(*line == "echo:hello-native");
        // Next read observes clean EOF
        const auto eofLine = client.readLine(4096, 2000);
        CHECK(!eofLine.has_value());
        CHECK(client.lastError() == SocketError::PeerClosed);
    }
    unixEcho.join();

    // Closing the server unlinks the socket; stale non-listening file -> Refused
    unixServer.close();
    CHECK(!std::filesystem::exists(sockPath));
    {
        const int staleFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        CHECK(staleFd >= 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, sockPath.c_str(), sockPath.size() + 1);
        CHECK(::bind(staleFd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0);
        ::close(staleFd);

        UnixClientSocket probe;
        CHECK(!probe.connect(sockPath, 200));
        CHECK(probe.lastError() == SocketError::Refused);
        UnixServerSocket::removeSocketFile(sockPath);
        CHECK(!std::filesystem::exists(sockPath));
    }

    // LoopbackTcpServer + TcpClientSocket (including CRLF stripping & cancel)
    LoopbackTcpServer tcpServer;
    CHECK_MSG(tcpServer.listen(0), tcpServer.lastErrorString());
    CHECK(tcpServer.port() != 0);

    std::jthread tcpPeer([&]() {
        pollfd pfd{tcpServer.fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 2000) <= 0) {
            return;
        }
        const int cfd = tcpServer.acceptNonBlocking();
        if (cfd < 0) {
            return;
        }
        const std::string greeting = "OK MPD 0.23.0\r\n";
        (void)::send(cfd, greeting.data(), greeting.size(), MSG_NOSIGNAL);
        pollfd cpfd{cfd, POLLIN, 0};
        if (::poll(&cpfd, 1, 2000) > 0) {
            char tmpBuf[128];
            (void)::recv(cfd, tmpBuf, sizeof(tmpBuf), 0);
            const std::string ok = "OK\n";
            (void)::send(cfd, ok.data(), ok.size(), MSG_NOSIGNAL);
        }
        // Keep connection open briefly to test cancellation on second read.
        ::poll(nullptr, 0, 400);
        ::close(cfd);
    });

    {
        std::atomic<bool> cancel{false};
        TcpClientSocket client;
        client.setCancelFlag(&cancel);
        CHECK_MSG(client.connect("127.0.0.1", tcpServer.port(), 2000), client.lastErrorString());
        const auto greet = client.readLine(1024, 2000);
        CHECK(greet.has_value());
        CHECK(*greet == "OK MPD 0.23.0");
        CHECK(client.writeAll("ping\n", 2000));
        const auto ok = client.readLine(1024, 2000);
        CHECK(ok.has_value());
        CHECK(*ok == "OK");

        // Trigger cancel during a blocking readLine
        std::jthread canceller([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            cancel.store(true, std::memory_order_release);
        });
        const auto cancelled = client.readLine(1024, 5000);
        CHECK(!cancelled.has_value());
        CHECK(client.lastError() == SocketError::Cancelled);
    }
    tcpPeer.join();
    tcpServer.close();
}

// ---------------------------------------------------------------------------
// 13. Signal, NativeTimer, EventLoop additions, ScopeGuard, Deadline,
//     LruCache, BinaryStream, Log
// ---------------------------------------------------------------------------

// A reply arrives as one long line in small pieces. Reading it has to take time
// in proportion to its length, not to the square of it.
void testSocketReadsLongLineInOnePass()
{
    constexpr size_t kLineBytes = 48 * 1024 * 1024;
    TempDir temp;
    const std::string path = (temp.path / "long.sock").string();
    UnixServerSocket server;
    CHECK(server.listen(path));
    UnixClientSocket client;
    CHECK(client.connect(path, 1000));
    const int peer = server.acceptNonBlocking();
    CHECK(peer >= 0);

    std::jthread writer([peer]() {
        // The socket does not block, so every byte is sent again until it is taken.
        const auto sendAll = [peer](std::string_view bytes) {
            while (!bytes.empty()) {
                const ssize_t n = ::send(peer, bytes.data(), bytes.size(), MSG_NOSIGNAL);
                if (n > 0) {
                    bytes.remove_prefix(static_cast<size_t>(n));
                } else if (errno == EAGAIN || errno == EINTR) {
                    pollfd pfd{peer, POLLOUT, 0};
                    (void)::poll(&pfd, 1, 100);
                } else {
                    return false;
                }
            }
            return true;
        };
        const std::string piece(64 * 1024, 'x');
        for (size_t sent = 0; sent < kLineBytes; sent += piece.size()) {
            if (!sendAll(piece)) return;
        }
        (void)sendAll("\nnext\n");
    });
    const auto started = std::chrono::steady_clock::now();
    const auto line = client.readLine(kLineBytes, 60000);
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    const auto next = client.readLine(64, 5000);
    writer.join();
    ::close(peer);

    CHECK(line.has_value() && line->size() == kLineBytes);
    CHECK(next.has_value() && *next == "next");
    CHECK_MSG(took < 3000, std::to_string(took) + " ms");
}

void testSignal()
{
    Signal<int, std::string> sig;
    CHECK(sig.empty());
    CHECK(sig.slotCount() == 0);

    std::vector<int> values;
    std::string lastLabel;
    const auto id1 = sig.connect([&](int v, std::string s) {
        values.push_back(v);
        lastLabel = std::move(s);
    });
    CHECK(id1 != 0);
    CHECK(sig.slotCount() == 1);

    sig.emit(7, "seven");
    sig(9, "nine");
    CHECK((values == std::vector<int>{7, 9}));
    CHECK(lastLabel == "nine");

    // ScopedConnection disconnects automatically on scope exit.
    int scopedCalls = 0;
    {
        ScopedConnection conn = sig.connectScoped([&](int, std::string) { ++scopedCalls; });
        CHECK(conn.connected());
        sig(1, "a");
        CHECK(scopedCalls == 1);
    }
    sig(2, "b");
    CHECK(scopedCalls == 1);

    // AliveToken guarded slots skip and prune after AliveGuard dies.
    int guardedCalls = 0;
    {
        AliveGuard guard;
        sig.connect(guard.token(), [&](int, std::string) { ++guardedCalls; });
        CHECK(sig.slotCount() == 2);
        sig(3, "c");
        CHECK(guardedCalls == 1);
    }
    sig(4, "d");
    CHECK(guardedCalls == 1);
    CHECK(sig.slotCount() == 1);

    // Re-entrancy: slot disconnects another slot and connects a new one mid-emit.
    Signal<> reentrant;
    int firstCount = 0;
    int secondCount = 0;
    int addedCount = 0;
    Signal<>::ConnectionId secondId = 0;
    reentrant.connect([&]() {
        ++firstCount;
        if (firstCount == 1) {
            CHECK(reentrant.disconnect(secondId));
            reentrant.connect([&]() { ++addedCount; });
        }
    });
    secondId = reentrant.connect([&]() { ++secondCount; });
    reentrant();
    CHECK(firstCount == 1);
    CHECK(secondCount == 0);
    CHECK(addedCount == 0);
    reentrant();
    CHECK(firstCount == 2);
    CHECK(secondCount == 0);
    CHECK(addedCount == 1);

    // Re-entrancy: slot destroys the Signal owner mid-emit without UAF.
    auto owner = std::make_unique<Signal<int>>();
    int afterDestroy = 0;
    owner->connect([&](int) {
        owner.reset();
    });
    owner->connect([&](int x) {
        afterDestroy = x;
    });
    owner->emit(42);
    CHECK(owner == nullptr);
    CHECK(afterDestroy == 42);

    // ScopedConnection safely outlives destroyed Signal.
    ScopedConnection dangling;
    {
        Signal<> ephemeral;
        dangling = ephemeral.connectScoped([]() {});
        CHECK(dangling.connected());
    }
    CHECK(!dangling.connected());
    dangling.disconnect();

    // Zero extra copies on emit (unconnected and const-ref subscribers),
    // inline-to-heap spill (>4 slots), and cross-lifetime slotCountToken.
    struct CopyTracked {
        int value = 0;
        int *copies = nullptr;
        CopyTracked(int v, int *c) : value(v), copies(c) {}
        CopyTracked(const CopyTracked &other) : value(other.value), copies(other.copies)
        {
            if (copies != nullptr) ++(*copies);
        }
        CopyTracked(CopyTracked &&) noexcept = default;
    };

    int copyCount = 0;
    CopyTracked payload{123, &copyCount};
    Signal<CopyTracked> trackedSig;
    CHECK(trackedSig.empty());
    trackedSig(payload);
    CHECK(copyCount == 0);

    int observedSum = 0;
    std::vector<ScopedConnection> conns;
    for (int i = 0; i < 6; ++i) {
        conns.push_back(trackedSig.connectScoped([&observedSum](const CopyTracked &item) {
            observedSum += item.value;
        }));
    }
    CHECK(!trackedSig.empty());
    CHECK(trackedSig.slotCount() == 6);
    trackedSig(payload);
    CHECK(observedSum == 6 * 123);
    CHECK(copyCount == 0);

    // Dead guarded slots past inline capacity (>4) prune cleanly and keep count accurate.
    {
        AliveGuard deadGuard;
        for (int i = 0; i < 5; ++i) {
            trackedSig.connect(deadGuard.token(), [](const CopyTracked &) {});
        }
        CHECK(trackedSig.slotCount() == 11);
    }
    trackedSig(payload);
    CHECK(trackedSig.slotCount() == 6);
    CHECK(copyCount == 0);

    std::shared_ptr<const std::atomic<size_t>> countToken;
    {
        Signal<int> observed;
        countToken = observed.slotCountToken();
        CHECK(countToken != nullptr);
        CHECK(countToken->load() == 0);
        auto c1 = observed.connectScoped([](int) {});
        CHECK(countToken->load() == 1);
        c1.disconnect();
        CHECK(countToken->load() == 0);
    }
    CHECK(countToken->load() == 0);
}

void testEventLoopAdditionsAndNativeTimer()
{
    EventLoop loop;
    CHECK(loop.pollFd() >= 0);
    CHECK(loop.nextTimeoutMs() == -1);
    CHECK(EventLoop::current() == nullptr);

    // EventLoopScope sets and restores EventLoop::current().
    {
        EventLoopScope scope(&loop);
        CHECK(EventLoop::current() == &loop);
    }
    CHECK(EventLoop::current() == nullptr);

    // pollFd() becomes readable when work is posted to the loop.
    loop.post([]() {});
    pollfd pfd{loop.pollFd(), POLLIN, 0};
    CHECK(::poll(&pfd, 1, 100) == 1);
    CHECK((pfd.revents & POLLIN) != 0);
    CHECK(loop.runOnce(0));

    // nextTimeoutMs() reports positive delay when a future timer is scheduled.
    const auto tid = loop.scheduleAfter(std::chrono::milliseconds(80), []() {});
    const int nextMs = loop.nextTimeoutMs();
    CHECK(nextMs >= 1 && nextMs <= 120);
    CHECK(loop.cancelTimer(tid));
    CHECK(loop.nextTimeoutMs() == -1);

    // NativeTimer single-shot, move-only, and auto-cancel on destruction.
    int singleFires = 0;
    bool activeInsideCallback = true;
    EventLoop *seenCurrent = nullptr;
    {
        NativeTimer timer(loop);
        timer.setSingleShot(true);
        timer.onTimeout([&]() {
            ++singleFires;
            activeInsideCallback = timer.isActive();
            seenCurrent = EventLoop::current();
            loop.quit();
        });
        timer.start(10);
        CHECK(timer.isActive());

        // Move timer while active.
        NativeTimer movedTimer = std::move(timer);
        CHECK(!timer.isActive());
        CHECK(movedTimer.isActive());
        loop.run();
        CHECK(!movedTimer.isActive());
    }
    CHECK(singleFires == 1);
    CHECK(!activeInsideCallback);
    CHECK(seenCurrent == &loop);

    // NativeTimer repeating bound implicitly via EventLoop::current().
    int repeatFires = 0;
    {
        EventLoopScope scope(&loop);
        NativeTimer repeater;
        repeater.setSingleShot(false);
        repeater.onTimeout([&]() {
            ++repeatFires;
            if (repeatFires == 3) {
                repeater.stop();
                loop.quit();
            }
        });
        repeater.start(10);
        CHECK(repeater.isActive());
        loop.run();
        CHECK(!repeater.isActive());
    }
    CHECK(repeatFires == 3);

    // Destroyed NativeTimer cancels itself before firing.
    int destroyedFires = 0;
    {
        NativeTimer doomed(loop);
        doomed.setSingleShot(true);
        doomed.onTimeout([&]() { ++destroyedFires; });
        doomed.start(10);
    }
    loop.scheduleAfter(std::chrono::milliseconds(40), [&]() { loop.quit(); });
    loop.run();
    CHECK(destroyedFires == 0);
}

void testScopeGuardAndDeadline()
{
    int count = 0;
    {
        auto g1 = makeScopeGuard([&]() { count += 10; });
        auto g2 = makeScopeGuard([&]() { count += 100; });
        g2.dismiss();
    }
    CHECK(count == 10);

    int value = 5;
    {
        ScopedValueRollback rollback(value, 99);
        CHECK(value == 99);
    }
    CHECK(value == 5);
    {
        ScopedValueRollback rollback(value, 77);
        CHECK(value == 77);
        rollback.commit();
    }
    CHECK(value == 77);

    // Deadline.
    const Deadline defaultExpired;
    CHECK(!defaultExpired.isForever());
    CHECK(defaultExpired.hasExpired());
    CHECK(defaultExpired.remainingTimeMs() == 0);

    const Deadline inf = Deadline::forever();
    CHECK(inf.isForever());
    CHECK(!inf.hasExpired());
    CHECK(inf.remainingTimeMs() == -1);

    const Deadline soon(40);
    CHECK(!soon.isForever());
    CHECK(!soon.hasExpired());
    CHECK(soon.remainingTimeMs() > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(55));
    CHECK(soon.hasExpired());
    CHECK(soon.remainingTimeMs() == 0);

    // ElapsedTimer.
    ElapsedTimer et;
    CHECK(!et.isValid());
    et.start();
    CHECK(et.isValid());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(et.elapsedMs() >= 15);
    CHECK(et.nsecsElapsed() >= 15'000'000);
    CHECK(et.hasExpired(10));
    const int64_t prev = et.restart();
    CHECK(prev >= 15);
    et.invalidate();
    CHECK(!et.isValid());
}

void testLruCacheAndBinaryStreamAndLog()
{
    // LruCache cost-bounded eviction and LRU promotion.
    LruCache<std::string, int> cache(10);
    CHECK(cache.insert("a", 1, 4));
    CHECK(cache.insert("b", 2, 4));
    CHECK(cache.totalCost() == 8);
    CHECK(cache.object("a") != nullptr && *cache.object("a") == 1); // promote "a"
    CHECK(cache.insert("c", 3, 4)); // evicts "b"
    CHECK(!cache.contains("b"));
    CHECK(cache.contains("a") && cache.contains("c"));
    CHECK(cache.totalCost() == 8);
    CHECK(!cache.insert("huge", 99, 11)); // exceeds maxCost
    auto taken = cache.take("a");
    CHECK(taken.has_value() && *taken == 1);
    CHECK(!cache.contains("a"));
    CHECK(cache.totalCost() == 4);

    // BinaryWriter / BinaryReader round-trip.
    BinaryWriter writer;
    writer.writeU8(0xAB);
    writer.writeBe16(0x1234);
    writer.writeBe32(0x12345678u);
    writer.writeBe64(0x0102030405060708ull);
    writer.writeLe16(0x1234);
    writer.writeLe32(0x12345678u);
    writer.writeLe64(0x0102030405060708ull);
    writer.writeBytes(std::string_view("hello"));

    BinaryReader reader(writer.bytes());
    uint8_t u8 = 0;
    uint16_t be16 = 0, le16 = 0;
    uint32_t be32 = 0, le32 = 0;
    uint64_t be64 = 0, le64 = 0;
    std::span<const uint8_t> tail;
    CHECK(reader.readU8(u8) && u8 == 0xAB);
    CHECK(reader.readBe16(be16) && be16 == 0x1234);
    CHECK(reader.readBe32(be32) && be32 == 0x12345678u);
    CHECK(reader.readBe64(be64) && be64 == 0x0102030405060708ull);
    CHECK(reader.readLe16(le16) && le16 == 0x1234);
    CHECK(reader.readLe32(le32) && le32 == 0x12345678u);
    CHECK(reader.readLe64(le64) && le64 == 0x0102030405060708ull);
    CHECK(reader.readBytes(5, tail));
    CHECK(std::string_view(reinterpret_cast<const char *>(tail.data()), tail.size()) == "hello");
    CHECK(reader.atEnd() && reader.ok());
    CHECK(!reader.readU8(u8));
    CHECK(!reader.ok());

    // Log filter rules.
    setLogFilterRules("muzaiten.*.debug=false\nmuzaiten.test.debug=true");
    CHECK(!isLogEnabled("muzaiten.other", LogLevel::Debug));
    CHECK(isLogEnabled("muzaiten.test", LogLevel::Debug));
    CHECK(isLogEnabled("muzaiten.other", LogLevel::Warn));
    CHECK(formatLogString("n=%d s=%s", 42, "ok") == "n=42 s=ok");

    // Natural case-insensitive comparison.
    CHECK(compareNaturalCaseInsensitive("Track 2", "Track 11") < 0);
    CHECK(compareNaturalCaseInsensitive("track 10", "TRACK 2") > 0);
    CHECK(compareNaturalCaseInsensitive("Björk 2", "björk 10") < 0);
    CHECK(compareNaturalCaseInsensitive("abc", "ABC") == 0);

    // XmlReader (entities, CDATA, attributes, self-closing, malformed).
    {
        XmlReader xml(R"(<?xml version="1.0"?><lfm status="ok"><error code="9">Bad &amp; &lt;key&gt; &#x41;</error><empty/></lfm>)");
        bool sawLfm = false;
        std::string errText;
        int errCode = 0;
        int emptyClose = 0;
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == "lfm") {
                sawLfm = xml.attribute("status") == std::optional<std::string_view>("ok");
            } else if (xml.isStartElement() && xml.name() == "error") {
                errCode = std::stoi(std::string(*xml.attribute("code")));
                errText = xml.readElementText(true);
            } else if (xml.isEndElement() && xml.name() == "empty") {
                ++emptyClose;
            }
        }
        CHECK(!xml.hasError());
        CHECK(sawLfm);
        CHECK(errCode == 9);
        CHECK(errText == "Bad & <key> A");
        CHECK(emptyClose == 1);
    }
    {
        XmlReader bad("<lfm><unclosed></lfm>");
        while (!bad.atEnd()) bad.readNext();
        CHECK(bad.hasError());
    }

    // Url parsing and formatting.
    {
        auto u = parseUrl("https://example.com:8443/path?a=1#frag");
        CHECK(u.has_value());
        CHECK(u->scheme == "https");
        CHECK(u->host == "example.com");
        CHECK(u->port == 8443);
        CHECK(u->origin() == "https://example.com:8443");
        CHECK(u->toString() == "https://example.com:8443/path?a=1#frag");

        auto v6 = parseUrl("http://[::1]:8080/stream");
        CHECK(v6.has_value());
        CHECK(v6->ipv6Host);
        CHECK(v6->host == "::1");
        CHECK(v6->port == 8080);
        CHECK(formatHttpEndpoint(v6->host, v6->port) == "http://[::1]:8080");

        CHECK(!parseUrl("relative/path").has_value());
        CHECK(!parseUrl("https://bad host/a").has_value());
        CHECK(!parseUrl("https://example.com/%ZZ").has_value());
        CHECK(localPathFromFileUrlFlexible("file://localhost/tmp/a.flac") == std::optional<std::string>("/tmp/a.flac"));

        // utf8ToUtf16Strict preserves leading U+FEFF BOM, embedded NUL, and supplementary emoji.
        const std::string withBom("\xEF\xBB\xBF" "hi" "\0" "\xF0\x9F\x99\x82", 10);
        const auto decoded = utf8ToUtf16Strict(withBom);
        CHECK(decoded.has_value());
        if (decoded) {
            CHECK(decoded->size() == 6);
            CHECK((*decoded)[0] == static_cast<char16_t>(0xFEFF));
            CHECK((*decoded)[1] == u'h');
            CHECK((*decoded)[2] == u'i');
            CHECK((*decoded)[3] == static_cast<char16_t>(0));
            CHECK((*decoded)[4] == static_cast<char16_t>(0xD83D));
            CHECK((*decoded)[5] == static_cast<char16_t>(0xDE42));
        }
        CHECK(!utf8ToUtf16Strict(std::string_view("\xC0\xAF", 2)).has_value());
        CHECK(!utf8ToUtf16Strict(std::string_view("\xED\xA0\x80", 3)).has_value());
    }
}

void testNativeRuntimeHardening()
{
    // 1. JSON nesting depth limit (pre-parse scanner with string/escape handling).
    {
        // Depth 1024 passes; 1025 fails; deep bomb fails fast without stack overflow.
        const std::string depth1024 = std::string(1024, '[') + std::string(1024, ']');
        CHECK(parseJson(depth1024).has_value());

        const std::string depth1025 = std::string(1025, '[') + std::string(1025, ']');
        const auto tooDeep = parseJson(depth1025);
        CHECK(!tooDeep.has_value());

        const std::string deepBomb = std::string(100000, '[') + std::string(100000, ']');
        CHECK(!parseJson(deepBomb).has_value());
        CHECK(!parseJsonArray(deepBomb).has_value());

        // Custom depth cap enforced on parseJsonObject as well.
        CHECK(parseJsonObject(R"({"a":{"b":1}})", kDefaultMaxJsonBytes, 2).has_value());
        CHECK(!parseJsonObject(R"({"a":{"b":{"c":1}}})", kDefaultMaxJsonBytes, 2).has_value());

        // Valid JSON strings containing thousands of brackets and escaped quotes/backslashes pass.
        const std::string bracketsInString = R"({"payload":")" + std::string(2500, '[')
            + R"(\"\\\\\"{{{{{{{{)" + R"("})";
        const auto parsedStr = parseJson(bracketsInString);
        CHECK_MSG(parsedStr.has_value(), parsedStr.has_value() ? "" : parsedStr.error());
        CHECK(getString(*parsedStr, "payload").size() > 2500);

        // Escaped trailing backslash before closing quote closes the string properly,
        // so brackets after it DO count toward nesting depth.
        const std::string afterEscapedBackslash = R"(["\\",)" + std::string(1024, '[')
            + std::string(1024, ']') + "]";
        CHECK(!parseJson(afterEscapedBackslash).has_value());
    }

    // 2. EventLoop hardening: quit task preservation, timer heap compaction,
    //    wakeup coalescing, and concurrent timer/FD cancellation.
    {
        // Quit preserves remaining queued tasks in FIFO order instead of dropping them.
        EventLoop loop;
        std::vector<int> executed;
        loop.post([&]() {
            executed.push_back(1);
            loop.quit();
            CHECK(loop.quitRequested());
        });
        loop.post([&]() { executed.push_back(2); });
        loop.post([&]() { executed.push_back(3); });
        loop.run();
        CHECK((executed == std::vector<int>{1}));
        CHECK(!loop.quitRequested());

        // Subsequent run drains preserved tasks in original order before newer posts.
        loop.post([&]() {
            executed.push_back(4);
            loop.quit();
        });
        loop.run();
        CHECK((executed == std::vector<int>{1, 2, 3, 4}));

        // Timer heap compaction bounds heap growth under repeated debounce cancel/reschedule.
        EventLoop::TimerId lastTimer = 0;
        for (int i = 0; i < 500; ++i) {
            if (lastTimer != 0) {
                CHECK(loop.cancelTimer(lastTimer));
            }
            lastTimer = loop.scheduleAfter(std::chrono::milliseconds(60000), []() {});
        }
        CHECK(loop.timerHeapSize() <= 64);
        CHECK(loop.cancelTimer(lastTimer));

        // Cross-thread wakeup coalescing burst: all posted tasks delivered without lost wakeups.
        std::atomic<int> burstDelivered{0};
        constexpr int kBurstCount = 500;
        std::jthread producer([&]() {
            for (int i = 0; i < kBurstCount; ++i) {
                loop.post([&]() {
                    if (burstDelivered.fetch_add(1, std::memory_order_acq_rel) + 1 == kBurstCount) {
                        loop.quit();
                    }
                });
            }
        });
        loop.run();
        producer.join();
        CHECK(burstDelivered.load() == kBurstCount);

        // Concurrent timer and FD cancellation from another thread while loop runs.
        int pipeFds[2] = {-1, -1};
        CHECK(::pipe2(pipeFds, O_NONBLOCK | O_CLOEXEC) == 0);
        std::atomic<int> fdCallbacks{0};
        CHECK(loop.addFd(pipeFds[0], EPOLLIN, [&](uint32_t) {
            char buf[32];
            (void)::read(pipeFds[0], buf, sizeof(buf));
            fdCallbacks.fetch_add(1, std::memory_order_relaxed);
        }));
        const char byte = 'x';
        CHECK(::write(pipeFds[1], &byte, 1) == 1);

        std::vector<EventLoop::TimerId> timerIds;
        for (int i = 0; i < 64; ++i) {
            timerIds.push_back(loop.scheduleAfter(std::chrono::milliseconds(i % 5), []() {}));
        }

        std::jthread canceller([&]() {
            for (auto id : timerIds) {
                (void)loop.cancelTimer(id);
            }
            (void)loop.removeFd(pipeFds[0]);
            loop.post([&]() { loop.quit(); });
        });
        loop.run();
        canceller.join();
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
    }

    // 3. ThreadPool hardening: worker exception safety, submitTo return bool,
    //    and concurrent/self shutdown safety.
    {
        ThreadPool pool(2, "mzt-hard");
        std::atomic<int> ranAfterThrow{0};
        CHECK(pool.submitDetached([]() {
            throw std::runtime_error("intentional test exception");
        }));
        CHECK(pool.submitDetached([]() {
            throw 42;
        }));
        CHECK(pool.submitDetached([&]() {
            ranAfterThrow.fetch_add(1, std::memory_order_release);
        }));
        pool.waitForIdle();
        CHECK(ranAfterThrow.load(std::memory_order_acquire) == 1);

        EventLoop loop;
        AliveGuard deadGuard;
        deadGuard.invalidate();
        CHECK(!pool.submitTo(loop, deadGuard.token(), []() { return 1; }, [](int) {}));

        // Concurrent shutdown from two threads does not race or crash.
        std::jthread s1([&]() { pool.shutdown(true); });
        std::jthread s2([&]() { pool.shutdown(true); });
        s1.join();
        s2.join();
        CHECK(pool.workerCount() == 0);
        CHECK(!pool.submitDetached([]() {}));
        CHECK(!pool.submitTo(loop, []() { return 1; }, [](int) {}));

        // Self-shutdown from inside a worker thread detaches cleanly without deadlock.
        auto selfPool = std::make_unique<ThreadPool>(2, "mzt-self");
        std::atomic<bool> selfShutdownDone{false};
        CHECK(selfPool->submitDetached([p = selfPool.get(), &selfShutdownDone]() {
            p->shutdown(false);
            selfShutdownDone.store(true, std::memory_order_release);
        }));
        for (int i = 0; i < 200 && !selfShutdownDone.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(selfShutdownDone.load(std::memory_order_acquire));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    // 4. SqliteDb hardening: exec() drains row-returning statements; parameterIndex()
    //    works for both short (stack buffer) and long (>128B) parameter names.
    {
        auto dbRes = SqliteDb::openMemory();
        CHECK(dbRes.has_value());
        SqliteDb db = std::move(*dbRes);
        CHECK(db.exec("CREATE TABLE nums (v INTEGER PRIMARY KEY);").has_value());
        CHECK(db.exec("INSERT INTO nums(v) VALUES (1),(2),(3);").has_value());

        // Row-returning INSERT ... RETURNING drained to SQLITE_DONE by exec().
        {
            auto ins = db.prepare("INSERT INTO nums(v) VALUES (4),(5) RETURNING v;");
            CHECK(ins.has_value());
            CHECK_MSG(ins->exec().has_value(), "SqliteStmt::exec() should drain RETURNING rows");
            // Statement is at SQLITE_DONE, so DROP TABLE succeeds immediately without reset().
            CHECK(db.exec("CREATE TABLE extra (x INTEGER);").has_value());
        }
        {
            auto sel = db.prepare("SELECT v FROM nums;");
            CHECK(sel.has_value());
            CHECK(sel->exec().has_value());
            CHECK(db.exec("DROP TABLE nums;").has_value());
        }

        // Short and long (>128 bytes) named parameter lookup.
        const std::string longParam = ":" + std::string(180, 'p');
        auto stmt = db.prepare("SELECT :short_p, " + longParam + ";");
        CHECK(stmt.has_value());
        CHECK(stmt->parameterIndex(":short_p") == 1);
        CHECK(stmt->parameterIndex(longParam) == 2);
        CHECK(stmt->bind(":short_p", 11));
        CHECK(stmt->bind(longParam, 22));
        auto row = stmt->step();
        CHECK(row.has_value() && *row);
        CHECK(stmt->columnInt(0) == 11);
        CHECK(stmt->columnInt(1) == 22);
    }

    // 5. Sockets hardening: hostname resolution respects cancelFlag_ and timeoutMs,
    //    and connects cleanly to localhost.
    {
        LoopbackTcpServer server;
        CHECK(server.listen(0));

        // Pre-cancelled connect fails immediately with Cancelled.
        std::atomic<bool> cancel{true};
        TcpClientSocket cancelledSock;
        cancelledSock.setCancelFlag(&cancel);
        CHECK(!cancelledSock.connect("localhost", server.port(), 2000));
        CHECK(cancelledSock.lastError() == SocketError::Cancelled);

        // Zero-timeout hostname connect fails promptly with Timeout without blocking.
        TcpClientSocket zeroTimeoutSock;
        CHECK(!zeroTimeoutSock.connect("nonexistent.invalid", 80, 0));
        CHECK(zeroTimeoutSock.lastError() == SocketError::Timeout);

        // Hostname "localhost" resolves and connects to loopback server.
        TcpClientSocket hostSock;
        CHECK_MSG(hostSock.connect("localhost", server.port(), 2000), hostSock.lastErrorString());
        CHECK(hostSock.isOpen());
    }

    // 6. Fs hardening: ensurePrivateDir symlink rejection (with/without trailing slash)
    //    and non-directory rejection via O_NOFOLLOW + fchmod.
    {
        TempDir tmp;
        const auto realDir = tmp.path / "real";
        CHECK(ensureDir(realDir, 0755).has_value());
        ::chmod(realDir.c_str(), 0755);

        const auto symDir = tmp.path / "sym-dir";
        std::filesystem::create_symlink(realDir, symDir);
        CHECK(!ensurePrivateDir(symDir).has_value());
        // Trailing slash must NOT bypass O_NOFOLLOW.
        CHECK(!ensurePrivateDir(symDir / "").has_value());

        const auto danglingSym = tmp.path / "dangling-sym";
        std::filesystem::create_symlink(tmp.path / "missing-target", danglingSym);
        CHECK(!ensurePrivateDir(danglingSym).has_value());

        const auto regFile = tmp.path / "regular-file";
        CHECK(atomicWriteFile(regFile, std::string_view("hi"), 0644).has_value());
        CHECK(!ensurePrivateDir(regFile).has_value());

        // Real directory gets tightened to 0700 and realDir was untouched by symlink attempts.
        struct stat st{};
        CHECK(::lstat(realDir.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0755);
        CHECK(ensurePrivateDir(realDir).has_value());
        CHECK(::lstat(realDir.c_str(), &st) == 0);
        CHECK((st.st_mode & 0777) == 0700);
    }

    // 7. Crypto hardening: streaming zlibUncompressPrefixed rejects corrupt-header bombs
    //    and length mismatches, and round-trips multi-chunk payloads cleanly.
    {
        // Multi-chunk (>64 KiB) round-trip.
        std::string largePayload(100 * 1024, '\0');
        for (size_t i = 0; i < largePayload.size(); ++i) {
            largePayload[i] = static_cast<char>((i * 31u + 17u) & 0xFFu);
        }
        const auto compressed = zlibCompressPrefixed(largePayload);
        CHECK(compressed.size() > 4);
        const auto restored = zlibUncompressPrefixed(compressed);
        CHECK(restored.has_value());
        CHECK(restored->size() == largePayload.size());
        CHECK(std::memcmp(restored->data(), largePayload.data(), largePayload.size()) == 0);

        // 10-byte corrupt-header bomb claiming 64 MiB uncompressed length.
        const std::vector<uint8_t> bomb{0x04, 0x00, 0x00, 0x00, 'b', 'a', 'd', 'z', 'i', 'p'};
        CHECK(!zlibUncompressPrefixed(bomb).has_value());

        // Valid compressed stream with inflated length prefix must be rejected.
        auto mismatched = zlibCompressPrefixed(std::string_view("hello world"));
        mismatched[0] = 0x00;
        mismatched[1] = 0x10;
        mismatched[2] = 0x00;
        mismatched[3] = 0x00; // claims 1 MiB for an 11-byte stream
        CHECK(!zlibUncompressPrefixed(mismatched).has_value());

        // Truncated stream rejected.
        std::vector<uint8_t> truncated(compressed.begin(), compressed.begin() + 12);
        CHECK(!zlibUncompressPrefixed(truncated).has_value());
    }
}

// An address that never answers must leave time for the next one.
void testTcpConnectReachesSecondAddress()
{
    const auto listenOn = [](const char *address, std::uint16_t port) {
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        ::inet_pton(AF_INET, address, &addr.sin_addr);
        if (::bind(fd, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) != 0 || ::listen(fd, 0) != 0) {
            ::close(fd);
            return -1;
        }
        return fd;
    };
    const int answering = listenOn("127.0.0.1", 0);
    CHECK(answering >= 0);
    const auto closeAnswering = makeScopeGuard([&]() { ::close(answering); });
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    CHECK(::getsockname(answering, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
    const int silent = listenOn("127.0.0.2", ntohs(addr.sin_port));
    CHECK(silent >= 0);
    const auto closeSilent = makeScopeGuard([&]() { ::close(silent); });

    // A full accept queue makes the kernel drop further connection attempts.
    ::inet_pton(AF_INET, "127.0.0.2", &addr.sin_addr);
    std::vector<int> fillers;
    const auto closeFillers = makeScopeGuard([&]() { for (const int fd : fillers) ::close(fd); });
    for (int i = 0; i < 4; ++i) {
        fillers.push_back(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
        (void)::connect(fillers.back(), reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    }
    pollfd last{.fd = fillers.back(), .events = POLLOUT, .revents = 0};
    CHECK(::poll(&last, 1, 100) == 0);

    TcpClientSocket client;
    CHECK_MSG(client.connect(kTwoAddressHost, ntohs(addr.sin_port), 2000), client.lastErrorString());
    client.close();

    // A slow first address still wins when the second one refuses. The kernel
    // repeats a dropped attempt after a second, past the share of the first.
    ::shutdown(answering, SHUT_RDWR);
    std::jthread drain([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            pollfd next{.fd = silent, .events = POLLIN, .revents = 0};
            if (::poll(&next, 1, 20) != 1) continue;
            const int fd = ::accept4(silent, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd >= 0) ::close(fd);
        }
    });
    CHECK_MSG(client.connect(kTwoAddressHost, ntohs(addr.sin_port), 1900), client.lastErrorString());
}

} // namespace

int main()
{
    struct TestCase {
        const char *name;
        void (*fn)();
    };

    const TestCase cases[] = {
        {"EventLoop timers and cross-thread post", &testEventLoopTimersAndPost},
        {"EventLoop cancels a timer of the same batch", &testEventLoopCancelsTimerOfSameBatch},
        {"EventLoop FD watch and AliveGuard", &testEventLoopFdWatchAndAliveGuard},
        {"ThreadPool", &testThreadPool},
        {"SqliteDb", &testSqliteDb},
        {"HttpClient", &testHttpClient},
        {"HttpClient cancels another transfer from a callback", &testHttpCancelFromCallbackOfOtherTransfer},
        {"Process", &testProcess},
        {"Process stop ends the whole group", &testProcessStopEndsWholeGroup},
        {"Json", &testJson},
        {"Utf8", &testUtf8},
        {"LockFile recovers an unfinished record", &testLockFileRecoversUnfinishedRecord},
        {"Crypto", &testCrypto},
        {"Fs", &testFs},
        {"LockFile race has one winner", &testLockFileRaceHasOneWinner},
        {"NetAddr", &testNetAddr},
        {"Atomic write of the longest file name", &testAtomicWriteOfLongestFileName},
        {"Sockets", &testSockets},
        {"Socket reads a long line in one pass", &testSocketReadsLongLineInOnePass},
        {"Signal", &testSignal},
        {"TCP connect reaches the second address", &testTcpConnectReachesSecondAddress},
        {"EventLoop additions and NativeTimer", &testEventLoopAdditionsAndNativeTimer},
        {"ScopeGuard and Deadline", &testScopeGuardAndDeadline},
        {"LruCache, BinaryStream, and Log", &testLruCacheAndBinaryStreamAndLog},
        {"Native runtime hardening", &testNativeRuntimeHardening},
    };

    for (const auto &tc : cases) {
        const int before = gFailures;
        tc.fn();
        if (gFailures == before) {
            std::cout << "PASS: " << tc.name << "\n";
        } else {
            std::cerr << "FAILED: " << tc.name << "\n";
        }
    }

    if (gFailures != 0) {
        std::cerr << gFailures << " failure(s)\n";
        return 1;
    }
    std::cout << "All native foundation tests passed.\n";
    return 0;
}
