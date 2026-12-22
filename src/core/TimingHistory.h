#pragma once

#include "native/Json.h"
#include "native/Signal.h"

#include <QByteArray>
#include <QList>
#include <QString>

#include <deque>
#include <mutex>
#include <optional>

// The process-local history contains only timing protocol fields.
class TimingHistory final {
public:
    static TimingHistory &instance();
    void startup(const char *phase, qint64 us, bool ok);
    muzaiten::native::Json timeline() const;
    void host(quint64 attempt, qint64 us, const QByteArray &correlation, const char *stage, bool ok,
              const char *reason = nullptr, std::optional<qint64> gapNs = {});
    void bind(quint64 attempt, quint64 helperRun, const QByteArray &token);
    void helper(quint64 helperRun, const muzaiten::native::Json &row);
    muzaiten::native::Json playback(QString correlation, bool last) const;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<> changed;

private:
    struct Binding { quint64 run; QByteArray token; };
    struct Play {
        quint64 id;
        muzaiten::native::Json rows = muzaiten::native::Json::array();
        QList<Binding> bindings;
    };
    mutable std::mutex m_mutex;
    muzaiten::native::Json m_startup = muzaiten::native::Json::array();
    std::deque<Play> m_plays;
    std::deque<std::pair<quint64, muzaiten::native::Json>> m_earlyGateway;
    muzaiten::native::AliveGuard m_alive;
};
