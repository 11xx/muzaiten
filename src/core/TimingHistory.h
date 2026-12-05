#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <deque>
#include <mutex>
#include <optional>

// The process-local history contains only timing protocol fields.
class TimingHistory final : public QObject {
    Q_OBJECT
public:
    static TimingHistory &instance();
    void startup(const char *phase, qint64 us, bool ok);
    QJsonArray timeline() const;
    void host(quint64 attempt, qint64 us, const QByteArray &correlation, const char *stage, bool ok,
              const char *reason = nullptr, std::optional<qint64> gapNs = {});
    void bind(quint64 attempt, quint64 helperRun, const QByteArray &token);
    void helper(quint64 helperRun, const QJsonObject &row);
    QJsonObject playback(QString correlation, bool last) const;
signals:
    void changed();
private:
    struct Binding { quint64 run; QByteArray token; };
    struct Play {
        quint64 id;
        QJsonArray rows;
        QList<Binding> bindings;
    };
    mutable std::mutex m_mutex;
    QJsonArray m_startup;
    std::deque<Play> m_plays;
    std::deque<std::pair<quint64, QJsonObject>> m_earlyGateway;
};
