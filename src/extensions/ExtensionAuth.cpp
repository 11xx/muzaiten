#include "extensions/ExtensionAuth.h"
#include "extensions/ExtensionSecrets.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Sockets.h"
#include "native/Url.h"
#include "native/Utf8.h"

#include <sodium.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_set>

using namespace ExtensionSignIn;

namespace {
constexpr int maxInteractionMs = 120000;
constexpr int maxFlowMs = 300000;
constexpr int maxTickets = 16;
constexpr std::size_t maxHttpBytes = 8192;

std::string token() { return muzaiten::native::randomHex(16); }

void wipeString(std::string &bytes)
{
    if (!bytes.empty()) {
        sodium_memzero(bytes.data(), bytes.size());
    }
    bytes.clear();
}

bool isValidLoopbackPath(std::string_view path) noexcept
{
    if (path.size() < 2 || path[0] != '/') return false;
    bool prevSlash = true;
    for (std::size_t i = 1; i < path.size(); ++i) {
        const char c = path[i];
        if (c == '/') {
            if (prevSlash) return false;
            prevSlash = true;
            continue;
        }
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
        prevSlash = false;
    }
    return !prevSlash;
}

int hexNibble(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool percentDecodeStrict(std::string_view input, std::string &out)
{
    out.clear();
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%') {
            if (i + 2 >= input.size()) return false;
            const int hi = hexNibble(input[i + 1]);
            const int lo = hexNibble(input[i + 2]);
            if (hi < 0 || lo < 0) return false;
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(input[i]);
        }
    }
    return true;
}

bool parseCallbackQuery(std::string_view sv, std::vector<std::string> &states,
                        std::vector<std::string> &codes, std::vector<std::string> &errors)
{
    for (const char ch : sv) {
        const auto u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u >= 0x7F || ch == '#') return false;
    }
    std::string keyBuf;
    std::string valBuf;
    size_t pos = 0;
    while (pos <= sv.size()) {
        const size_t amp = sv.find('&', pos);
        const std::string_view part = (amp == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, amp - pos);
        if (!part.empty()) {
            const size_t eq = part.find('=');
            const std::string_view rawKey = (eq == std::string_view::npos) ? part : part.substr(0, eq);
            const std::string_view rawVal = (eq == std::string_view::npos) ? std::string_view{} : part.substr(eq + 1);
            if (!percentDecodeStrict(rawKey, keyBuf) || !percentDecodeStrict(rawVal, valBuf)) {
                wipeString(keyBuf);
                wipeString(valBuf);
                return false;
            }
            if (keyBuf == "state") states.push_back(valBuf);
            else if (keyBuf == "code") codes.push_back(valBuf);
            else if (keyBuf == "error") errors.push_back(valBuf);
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    wipeString(keyBuf);
    wipeString(valBuf);
    return true;
}

std::string bounded(const muzaiten::native::Json &object, std::string_view key, std::size_t limit)
{
    const auto value = muzaiten::native::getString(object, key);
    if (value.empty() || value.size() > limit || !muzaiten::native::isValidUtf8(value)) return {};
    std::size_t offset = 0;
    char32_t cp = 0;
    while (offset < value.size()) {
        offset += muzaiten::native::decodeUtf8(value, offset, cp);
        if (muzaiten::native::isUnicodeControlOrFormat(cp)) return {};
    }
    return value;
}

std::string httpsUrl(const muzaiten::native::Json &params)
{
    const std::string raw = bounded(params, "url", 4096);
    const auto parsed = muzaiten::native::parseUrl(raw);
    if (!parsed || parsed->scheme != "https" || parsed->host.empty()
        || parsed->authority.find('@') != std::string::npos) return {};
    return parsed->toString();
}

std::optional<Form> parseForm(const muzaiten::native::Json &params)
{
    const auto kind = muzaiten::native::getString(params, "kind");
    if (kind == "confirm") return Confirm{};
    if (kind == "choose") {
        Choose choose;
        const auto choices = muzaiten::native::getArrayOrEmpty(params, "choices");
        if (choices.empty() || choices.size() > 8) return {};
        for (const auto &choice : choices) {
            Choice item{bounded(choice, "id", 64), bounded(choice, "label", 160)};
            if (item.id.empty() || item.label.empty() || std::ranges::any_of(choose.options,
                    [&item](const auto &other) { return other.id == item.id; })) return {};
            choose.options.push_back(std::move(item));
        }
        return choose;
    }
    if (kind == "open-url") {
        const auto url = httpsUrl(params);
        const auto callback = bounded(params, "callback_ticket", 32);
        if (url.empty() || (params.is_object() && params.contains("callback_ticket") && callback.empty())) return {};
        return OpenUrl{url, callback};
    }
    if (kind == "loopback-wait") {
        const auto path = bounded(params, "path", 128);
        if (!isValidLoopbackPath(path)) return {};
        return Loopback{path};
    }
    if (kind == "device-code") {
        const auto url = httpsUrl(params);
        const auto code = bounded(params, "code", 64);
        if (url.empty() || code.empty() || !params.is_object() || !params.contains("expires_in_ms")) return {};
        return DeviceCode{url, code};
    }
    if (kind == "masked-input") {
        const auto credential = muzaiten::native::getString(params, "credential");
        if (credential != "password" && credential != "token" && credential != "one-time-code") return {};
        return MaskedInput{credential};
    }
    return {};
}
} // namespace

bool ExtensionSignIn::validMaskedValue(const std::string &value)
{
    constexpr std::size_t byteLimit = 1024;
    return !value.empty() && value.size() <= byteLimit && muzaiten::native::isValidUtf8(value);
}

std::string Launch::claim()
{
    auto expected = Status::Pending;
    if (m_expires.hasExpired() || !m_status.compare_exchange_strong(expected, Status::Claimed)) return {};
    return m_url;
}

void Launch::revoke()
{
    auto expected = Status::Pending;
    m_status.compare_exchange_strong(expected, Status::Revoked);
}

class ExtensionAuth::Callback final : public std::enable_shared_from_this<ExtensionAuth::Callback> {
public:
    Callback(muzaiten::native::EventLoop &loop, std::string path, muzaiten::native::Deadline expiry,
             std::function<bool(std::string, muzaiten::native::Json)> terminal)
        : m_loop(loop), m_path(std::move(path)), m_state(token()), m_expiry(expiry), m_terminal(std::move(terminal))
    {
    }

    ~Callback() { stop(); }

    bool listen()
    {
        if (!m_server.listen(/*port=*/0, /*backlog=*/4)) {
            return false;
        }
        std::weak_ptr<Callback> weakSelf = shared_from_this();
        m_loop.addFd(m_server.fd(), EPOLLIN, [weakSelf](uint32_t) {
            if (auto self = weakSelf.lock()) {
                self->acceptPending();
            }
        });
        return true;
    }

    void describe(muzaiten::native::Json &reply) const
    {
        reply["redirect_uri"] = "http://127.0.0.1:" + std::to_string(m_server.port()) + m_path;
        reply["state"] = m_state;
    }

    void stop()
    {
        m_alive.invalidate();
        if (m_server.fd() >= 0) {
            m_loop.removeFd(m_server.fd());
        }
        m_server.close();
        for (const auto &conn : std::exchange(m_conns, {})) {
            closeConn(conn);
        }
    }

    void arm() { m_armed = true; }
    void setLaunch(std::shared_ptr<Launch> launch) { m_launch = std::move(launch); }
    bool armed() const { return m_armed || (m_launch && m_launch->claimed()); }

private:
    struct Conn final {
        int fd = -1;
        std::string buffer;
        muzaiten::native::NativeTimer timeoutTimer;

        Conn(int socketFd, muzaiten::native::EventLoop &loop)
            : fd(socketFd)
            , timeoutTimer(loop)
        {
        }

        ~Conn()
        {
            timeoutTimer.stop();
            wipeString(buffer);
            if (fd >= 0) {
                ::close(fd);
                fd = -1;
            }
        }
    };

    void closeConn(const std::shared_ptr<Conn> &conn)
    {
        if (!conn) {
            return;
        }
        conn->timeoutTimer.stop();
        if (conn->fd >= 0) {
            m_loop.removeFd(conn->fd);
            ::close(conn->fd);
            conn->fd = -1;
        }
        wipeString(conn->buffer);
    }

    void acceptPending()
    {
        if (!m_alive.token().alive()) {
            return;
        }
        std::weak_ptr<Callback> weakSelf = shared_from_this();
        for (;;) {
            const int clientFd = m_server.acceptNonBlocking();
            if (clientFd < 0) {
                break;
            }
            if (m_conns.size() >= 4) {
                ::close(clientFd);
                continue;
            }
            auto conn = std::make_shared<Conn>(clientFd, m_loop);
            m_conns.insert(conn);
            m_loop.addFd(clientFd, EPOLLIN, [weakSelf, conn](uint32_t) {
                if (auto self = weakSelf.lock()) {
                    if (self->m_alive.token().alive()) {
                        self->read(conn);
                    }
                }
            });
            conn->timeoutTimer.setSingleShot(true);
            conn->timeoutTimer.onTimeout([weakSelf, conn]() {
                if (auto self = weakSelf.lock()) {
                    if (self->m_conns.erase(conn) > 0) {
                        self->closeConn(conn);
                    }
                }
            });
            conn->timeoutTimer.start(5000);
            read(conn);
        }
    }

    void replyAndClose(const std::shared_ptr<Conn> &conn, bool accepted)
    {
        if (!conn) {
            return;
        }
        conn->timeoutTimer.stop();
        if (conn->fd >= 0) {
            m_loop.removeFd(conn->fd);
        }
        const char *response = accepted
            ? "HTTP/1.1 204 No Content\r\nCache-Control: no-store\r\nReferrer-Policy: no-referrer\r\nConnection: close\r\n\r\n"
            : "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
        if (conn->fd >= 0) {
            const size_t total = std::strlen(response);
            size_t sent = 0;
            while (sent < total) {
                const ssize_t n = ::send(conn->fd, response + sent, total - sent, MSG_NOSIGNAL);
                if (n > 0) {
                    sent += static_cast<size_t>(n);
                    continue;
                }
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                break;
            }
            ::shutdown(conn->fd, SHUT_WR);
            ::close(conn->fd);
            conn->fd = -1;
        }
        wipeString(conn->buffer);
    }

    void read(const std::shared_ptr<Conn> &conn)
    {
        if (!conn || !m_conns.contains(conn) || conn->fd < 0) {
            return;
        }
        bool peerClosed = false;
        while (conn->buffer.size() < maxHttpBytes) {
            char chunk[2048];
            const size_t space = maxHttpBytes - conn->buffer.size();
            const ssize_t n = ::recv(conn->fd, chunk, std::min(sizeof(chunk), space), 0);
            if (n > 0) {
                conn->buffer.append(chunk, static_cast<size_t>(n));
                continue;
            }
            if (n == 0) {
                peerClosed = true;
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            m_conns.erase(conn);
            closeConn(conn);
            return;
        }

        const auto end = conn->buffer.find("\r\n\r\n");
        if (end == std::string::npos && conn->buffer.size() < maxHttpBytes) {
            if (peerClosed) {
                m_conns.erase(conn);
                replyAndClose(conn, false);
            }
            return;
        }

        std::string bytes = std::exchange(conn->buffer, {});
        const auto crlf = bytes.find("\r\n");
        const std::string_view firstLine = crlf == std::string::npos
            ? std::string_view(bytes)
            : std::string_view(bytes).substr(0, crlf);
        const auto startLine = muzaiten::native::split(firstLine, ' ', true);
        if (!armed() || m_expiry.hasExpired() || end == std::string::npos || end + 4 != bytes.size()
            || startLine.size() != 3 || startLine[0] != "GET"
            || (startLine[2] != "HTTP/1.1" && startLine[2] != "HTTP/1.0")) {
            wipeString(bytes);
            m_conns.erase(conn);
            replyAndClose(conn, false);
            return;
        }
        const std::string_view target = startLine[1];
        std::vector<std::string> states, codes, errors;
        if (target.find('?') != m_path.size() || !target.starts_with(m_path)
            || target.find('#') != std::string_view::npos
            || !parseCallbackQuery(target.substr(m_path.size() + 1), states, codes, errors)) {
            wipeString(bytes);
            m_conns.erase(conn);
            replyAndClose(conn, false);
            return;
        }
        const bool denied = codes.empty() && errors.size() == 1 && !errors.front().empty();
        const bool succeeded = errors.empty() && codes.size() == 1
            && !bounded(muzaiten::native::Json{{"code", codes.front()}}, "code", 2048).empty();
        bool stateMatches = false;
        if (states.size() == 1) {
            stateMatches = states.front().size() == m_state.size() && !m_state.empty()
                && sodium_memcmp(states.front().data(), m_state.data(), m_state.size()) == 0;
            wipeString(states.front());
        }
        wipeString(bytes);
        if (!stateMatches || (!denied && !succeeded)) {
            m_conns.erase(conn);
            replyAndClose(conn, false);
            return;
        }
        // Completing the ticket closes the listener and its other sockets.
        m_conns.erase(conn);
        const bool accepted = m_terminal(denied ? "denied" : "callback",
            succeeded ? muzaiten::native::Json{{"code", codes.front()}} : muzaiten::native::Json::object());
        replyAndClose(conn, accepted);
    }

    muzaiten::native::EventLoop &m_loop;
    muzaiten::native::AliveGuard m_alive;
    muzaiten::native::LoopbackTcpServer m_server;
    std::unordered_set<std::shared_ptr<Conn>> m_conns;
    const std::string m_path;
    const std::string m_state;
    const muzaiten::native::Deadline m_expiry;
    std::shared_ptr<Launch> m_launch;
    std::function<bool(std::string, muzaiten::native::Json)> m_terminal;
    bool m_armed = false;
};

struct ExtensionAuth::Ticket {
    Prompt prompt;
    muzaiten::native::Deadline expiry;
    std::shared_ptr<Callback> callback;
    std::shared_ptr<Launch> launch;
    ~Ticket()
    {
        if (launch) launch->revoke();
        if (callback) { callback->stop(); callback.reset(); }
    }
};

ExtensionAuth::ExtensionAuth(ExtensionProcess &process, ExtensionConnectionRef connection, std::string name,
                             std::string owner, Async::RequestId beginRequest, std::function<void()> changed,
                             muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent()),
      m_process(&process), m_processAlive(process.aliveToken()), m_connection(std::move(connection)),
      m_extensionName(std::move(name)), m_owner(std::move(owner)), m_flow(token()), m_changed(std::move(changed)),
      m_timer(*m_loop), m_deadline(maxFlowMs), m_beginRequest(beginRequest)
{
    m_timer.setSingleShot(true);
    m_timer.onTimeout([this]() { checkDeadline(); });
}

ExtensionAuth::~ExtensionAuth()
{
    m_alive.invalidate();
    m_timer.stop();
}

bool ExtensionAuth::live() const { return m_process != nullptr && m_processAlive.alive() && m_process->ready(); }

void ExtensionAuth::begin()
{
    auto params = m_connection.toJson();
    params["flow"] = m_flow;
    m_process->request(m_beginRequest, "auth.begin", std::move(params), 8000, [this, alive = m_alive.token()](auto result) {
        if (!alive.alive() || !active()) return;
        if (!result.ok() || m_firstTicket.empty()
            || muzaiten::native::getString(*result.value, "ticket") != m_firstTicket) {
            end(!live() ? State::Invalidated
                : m_nativeUnavailable ? State::Unavailable : State::Failed);
            return;
        }
        m_beginAccepted = true;
        checkDeadline();
        if (active()) m_changed();
    });
    if (active()) checkDeadline();
}

ExtensionAuth::Ticket *ExtensionAuth::visible() const
{
    if (m_foreground) return m_foreground.get();
    return m_loopback.get();
}

View ExtensionAuth::view() const
{
    View result{m_state, m_extensionName, m_connection.id, {}};
    if (auto *ticket = visible(); active() && m_beginAccepted && ticket && !ticket->launch) {
        result.prompt = ticket->prompt;
        if (ticket->callback) result.prompt->waiting = ticket->callback->armed();
        const auto destinationOnly = [](std::string &url) {
            if (const auto parsed = muzaiten::native::parseUrl(url)) {
                url = parsed->origin();
            }
        };
        if (auto *browser = std::get_if<OpenUrl>(&result.prompt->form)) destinationOnly(browser->url);
        if (auto *device = std::get_if<DeviceCode>(&result.prompt->form)) destinationOnly(device->url);
    }
    return result;
}

void ExtensionAuth::request(const muzaiten::native::Json &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                            IncomingReply reply)
{
    using muzaiten::native::Json;
    if (!active() || ExtensionConnectionRef::read(params) != m_connection
        || muzaiten::native::getString(params, "flow") != m_flow || m_deadline.hasExpired()) {
        reply(Json::object(), "stale_interaction");
        return;
    }
    const auto purpose = bounded(params, "purpose", 512);
    auto form = parseForm(params);
    std::int64_t lifetime = maxInteractionMs;
    if (!form || purpose.empty() || (params.is_object() && params.contains("expires_in_ms")
        && (!extensionPositiveInteger(muzaiten::native::getValue(params, "expires_in_ms"), lifetime)
            || lifetime > maxInteractionMs))) {
        reply(Json::object(), "invalid_interaction");
        return;
    }
    const auto *open = std::get_if<OpenUrl>(&*form);
    const bool paired = open && !open->callbackTicket.empty();
    if (paired && (!m_loopback || open->callbackTicket != m_loopback->prompt.ticket
        || m_loopback->expiry.hasExpired())) {
        reply(Json::object(), "stale_interaction");
        return;
    }
    if (m_issued >= maxTickets || m_foreground || (m_loopback && !paired)
        || (!m_firstTicket.empty() && !paired && (!m_continue || m_answers != 0))) {
        reply(Json::object(), "interaction_busy");
        return;
    }
    const auto id = token();
    const auto interval = std::min(lifetime, static_cast<std::int64_t>(m_deadline.remainingTimeMs()));
    if (interval <= 0 || !incoming->active()) { reply(Json::object(), "timeout"); return; }
    auto ticket = std::make_unique<Ticket>();
    ticket->prompt = {id, purpose, std::move(*form), false};
    ticket->expiry = muzaiten::native::Deadline(interval);
    Json details{{"ticket", id}, {"expires_in_ms", interval}};
    if (const auto *loop = std::get_if<Loopback>(&ticket->prompt.form)) {
        auto callback = std::make_shared<Callback>(*m_loop, loop->path, ticket->expiry,
                                                   [this, alive = m_alive.token(), id](std::string outcome, Json answer) {
            return alive.alive() && complete(id, outcome, std::move(answer));
        });
        ticket->callback = callback;
        if (!callback->listen()) {
            m_nativeUnavailable = true;
            reply(Json::object(), "interaction_unavailable");
            return;
        }
        callback->describe(details);
    }
    if (!incoming->active()) { reply(Json::object(), "timeout"); return; }
    m_nativeUnavailable = false;
    if (m_firstTicket.empty()) m_firstTicket = id;
    if (!paired) m_continue = false;
    ++m_issued;
    if (ticket->callback) m_loopback = std::move(ticket);
    else m_foreground = std::move(ticket);
    reply(std::move(details), {});
    // The ticket reply must reach the helper before a native answer can be submitted.
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
        if (active()) { checkDeadline(); m_changed(); }
    });
}

void ExtensionAuth::answer(const std::string &id, const std::string &value)
{
    auto *ticket = visible();
    if (!active() || !m_beginAccepted || !live() || !ticket || ticket->prompt.ticket != id
        || ticket->launch) return;
    if (ticket->expiry.hasExpired() || m_deadline.hasExpired()) { checkDeadline(); return; }
    const auto &form = ticket->prompt.form;
    if (std::holds_alternative<Confirm>(form) && value.empty()) {
        complete(id, "confirmed");
    } else if (const auto *choice = std::get_if<Choose>(&form)) {
        if (std::ranges::any_of(choice->options, [&value](const auto &option) { return option.id == value; }))
            complete(id, "chosen", muzaiten::native::Json{{"id", value}});
    } else if (std::holds_alternative<MaskedInput>(form)) {
        if (validMaskedValue(value))
            complete(id, "submitted", muzaiten::native::Json{{"value", value}});
    } else if (ticket->callback && value.empty()) {
        ticket->callback->arm();
        m_changed();
    }
}

std::shared_ptr<Launch> ExtensionAuth::prepareLaunch(const std::string &id)
{
    auto *ticket = visible();
    if (!active() || !m_beginAccepted || !live() || !ticket || ticket->prompt.ticket != id
        || ticket->launch || ticket->expiry.hasExpired() || m_deadline.hasExpired()) return {};
    std::string url;
    if (const auto *open = std::get_if<OpenUrl>(&ticket->prompt.form)) {
        url = open->url;
        if (!open->callbackTicket.empty()) {
            if (!m_loopback || m_loopback->expiry.hasExpired()
                || m_loopback->prompt.ticket != open->callbackTicket) return {};
        }
    } else if (const auto *device = std::get_if<DeviceCode>(&ticket->prompt.form)) {
        url = device->url;
    }
    if (url.empty()) return {};
    auto expiry = ticket->expiry;
    if (m_loopback && m_loopback->expiry < expiry) expiry = m_loopback->expiry;
    ticket->launch = std::make_shared<Launch>(url, expiry);
    if (m_loopback) m_loopback->callback->setLaunch(ticket->launch);
    return ticket->launch;
}

void ExtensionAuth::launched(const std::string &id, bool opened)
{
    if (!active() || !m_foreground || m_foreground->prompt.ticket != id || !m_foreground->launch) return;
    opened = opened && m_foreground->launch->claimed();
    if (m_loopback) {
        if (opened) m_loopback->callback->arm();
        m_loopback->callback->setLaunch({});
    }
    if (opened) complete(id, "opened");
    else end(State::Unavailable);
}

void ExtensionAuth::checkDeadline()
{
    if (!active()) return;
    if (!live()) { end(State::Invalidated, false); return; }
    if (m_deadline.hasExpired()) { end(State::TimedOut); return; }
    if (!m_beginAccepted && visible() && visible()->expiry.hasExpired()) { end(State::TimedOut); return; }
    if (m_loopback && m_loopback->expiry.hasExpired()) complete(m_loopback->prompt.ticket, "timed_out");
    if (m_foreground && m_foreground->expiry.hasExpired()) complete(m_foreground->prompt.ticket, "timed_out");
    if (!active()) return;
    auto remaining = m_deadline.remainingTimeMs();
    if (m_loopback) remaining = std::min(remaining, m_loopback->expiry.remainingTimeMs());
    if (m_foreground) remaining = std::min(remaining, m_foreground->expiry.remainingTimeMs());
    m_timer.start(static_cast<int>(std::max<std::int64_t>(1, remaining)));
}

void ExtensionAuth::sendAnswer(const std::string &id, const std::string &outcome, const muzaiten::native::Json &answer,
                               ExtensionProcess::Reply done)
{
    auto params = m_connection.toJson();
    params["flow"] = m_flow;
    params["ticket"] = id;
    params["outcome"] = outcome;
    if (answer.is_object() && !answer.empty()) params["answer"] = answer;
    m_process->request(0, "auth.answer", std::move(params), 8000, std::move(done));
}

bool ExtensionAuth::complete(const std::string &id, const std::string &outcome, muzaiten::native::Json answer)
{
    if (!active() || !live()) return false;
    const auto ticketId = id;
    auto &slot = m_loopback && m_loopback->prompt.ticket == ticketId ? m_loopback : m_foreground;
    if (!slot || slot->prompt.ticket != ticketId) return false;
    if (slot->expiry.hasExpired() || m_deadline.hasExpired() || outcome == "timed_out") {
        end(State::TimedOut);
        return false;
    }
    slot.reset();
    ++m_answers;
    sendAnswer(ticketId, outcome, answer, [this, alive = m_alive.token(), ticketId](auto result) {
        if (!alive.alive() || !active()) return;
        --m_answers;
        if (!result.ok()
            || !muzaiten::native::getBool(*result.value, "accepted", false)
            || muzaiten::native::getString(*result.value, "ticket") != ticketId) {
            end(live() ? State::Failed : State::Invalidated);
            return;
        }
        m_continue = muzaiten::native::getBool(*result.value, "continue", false);
        settle();
    });
    if (active()) m_changed();
    return true;
}

void ExtensionAuth::settle()
{
    if (m_loopback || m_foreground || m_answers) return;
    if (!m_continue) end(State::Finished);
    else if (m_issued >= maxTickets) end(State::Failed);
}

void ExtensionAuth::end(State state, bool deliver)
{
    if (!active()) return;
    m_state = state;
    m_timer.stop();
    const auto first = m_foreground ? m_foreground->prompt.ticket : std::string();
    const auto callback = m_loopback ? m_loopback->prompt.ticket : std::string();
    m_foreground.reset();
    m_loopback.reset();
    if (deliver && live()) {
        const std::string outcome = state == State::TimedOut ? "timed_out"
            : state == State::Cancelled ? "cancelled" : "interaction_unavailable";
        if (!first.empty()) sendAnswer(first, outcome, muzaiten::native::Json::object());
        if (!callback.empty() && live()) sendAnswer(callback, outcome, muzaiten::native::Json::object());
        if (!m_beginAccepted && live()) m_process->cancel(m_beginRequest);
    }
    m_changed();
}
