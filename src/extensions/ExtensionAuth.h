#pragma once

#include "extensions/ExtensionProcess.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"

#include <QList>
#include <variant>

namespace ExtensionSignIn {
inline const auto capability = QStringLiteral("auth.interaction");
bool validMaskedValue(const QString &value);

struct Confirm {};
struct Choice { QString id, label; };
struct Choose { QList<Choice> options; };
struct OpenUrl { QString url; QString callbackTicket; };
struct Loopback { QString path; };
struct DeviceCode { QString url; QString code; };
struct MaskedInput { QString credential; };
using Form = std::variant<Confirm, Choose, OpenUrl, Loopback, DeviceCode, MaskedInput>;

struct Prompt {
    QString ticket, purpose;
    Form form;
    bool waiting = false;
};
enum class State { Pending, Finished, Cancelled, TimedOut, Unavailable, Failed, Invalidated };
struct View {
    State state = State::Unavailable;
    QString extensionName, connectionId;
    std::optional<Prompt> prompt;
};

class Launch final {
public:
    Launch(QString url, muzaiten::native::Deadline expires) : m_url(std::move(url)), m_expires(expires) {}
    QString claim();
    bool claimed() const { return m_status == Status::Claimed; }
    void revoke();
private:
    enum class Status { Pending, Claimed, Revoked };
    const QString m_url;
    const muzaiten::native::Deadline m_expires;
    std::atomic<Status> m_status = Status::Pending;
};
}

class ExtensionAuth final {
public:
    using State = ExtensionSignIn::State;
    using View = ExtensionSignIn::View;
    using IncomingReply = ExtensionProcess::IncomingReply;

    ExtensionAuth(ExtensionProcess &process, ExtensionConnectionRef connection, QString name,
                  QString owner, Async::RequestId beginRequest, std::function<void()> changed,
                  muzaiten::native::EventLoop *loop = nullptr);
    ~ExtensionAuth();

    ExtensionAuth(const ExtensionAuth &) = delete;
    ExtensionAuth &operator=(const ExtensionAuth &) = delete;
    void begin();
    bool active() const { return m_state == State::Pending; }
    bool ownedBy(const QString &owner) const { return m_owner == owner; }
    View view() const;
    void request(const muzaiten::native::Json &params, const std::shared_ptr<ExtensionProcess::Incoming> &incoming,
                 IncomingReply reply);
    void answer(const QString &ticket, const QString &value);
    std::shared_ptr<ExtensionSignIn::Launch> prepareLaunch(const QString &ticket);
    void launched(const QString &ticket, bool opened);
    void end(State state, bool deliver = true);

private:
    class Callback;
    struct Ticket;
    Ticket *visible() const;
    bool live() const;
    void checkDeadline();
    bool complete(const QString &id, const QString &outcome, muzaiten::native::Json answer = muzaiten::native::Json::object());
    void sendAnswer(const QString &id, const QString &outcome, const muzaiten::native::Json &answer,
                    ExtensionProcess::Reply done = {});
    void settle();

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    ExtensionProcess *m_process = nullptr;
    muzaiten::native::AliveToken m_processAlive;
    const ExtensionConnectionRef m_connection;
    const QString m_extensionName, m_owner, m_flow;
    std::function<void()> m_changed;
    State m_state = State::Pending;
    muzaiten::native::NativeTimer m_timer;
    muzaiten::native::Deadline m_deadline;
    Async::RequestId m_beginRequest;
    QString m_firstTicket;
    bool m_beginAccepted = false, m_continue = false, m_nativeUnavailable = false;
    int m_answers = 0, m_issued = 0;
    std::unique_ptr<Ticket> m_foreground, m_loopback;
};
