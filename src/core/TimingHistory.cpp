#include "core/TimingHistory.h"
#include "core/PlaybackTiming.h"
#include "core/SecretRedactor.h"
#include <algorithm>

using namespace Qt::StringLiterals;

TimingHistory &TimingHistory::instance()
{
    static TimingHistory history;
    return history;
}

void TimingHistory::startup(const char *phase, qint64 us, bool ok)
{
    {
        const std::lock_guard lock(m_mutex);
        if (m_startup.size() >= 256) return;
        m_startup.append(QJsonObject{{u"phase"_s, QString::fromLatin1(phase)},
            {u"ms"_s, static_cast<double>(us) / 1000.0}, {u"ok"_s, ok}});
    }
    emit changed();
}

QJsonArray TimingHistory::timeline() const
{
    const std::lock_guard lock(m_mutex);
    return m_startup;
}

void TimingHistory::host(quint64 attempt, qint64 us, const QByteArray &correlation, const char *stage, bool ok,
                         const char *reason, std::optional<qint64> gapNs)
{
    {
        const std::lock_guard lock(m_mutex);
        if (qstrcmp(stage, "play-request") == 0) {
            if (m_plays.size() == 16) m_plays.pop_front();
            m_plays.push_back({attempt, {}, {}});
        }
        const auto play = std::ranges::find(m_plays, attempt, &Play::id);
        if (play == m_plays.end()) return;
        // Reserve host milestones even if a helper emits a burst of diagnostics.
        if (play->rows.size() >= 256) return;
        QJsonObject row{{u"ms"_s, static_cast<double>(us) / 1000.0}, {u"process"_s, u"host"_s},
            {u"correlation"_s, QString::fromLatin1(correlation)}, {u"stage"_s, QString::fromLatin1(stage)}, {u"ok"_s, ok}};
        if (reason) row.insert(u"reason"_s, muzaiten::SecretRedactor::global().redactString(QString::fromLatin1(reason)));
        if (gapNs) row.insert(u"gap_ns"_s, *gapNs);
        play->rows.append(row);
    }
    emit changed();
}

void TimingHistory::bind(quint64 attempt, quint64 helperRun, const QByteArray &token)
{
    {
        const std::lock_guard lock(m_mutex);
        const auto play = std::ranges::find(m_plays, attempt, &Play::id);
        if (play == m_plays.end() || play->bindings.size() >= 32) return;
        play->bindings.append({helperRun, token});
        std::erase_if(m_earlyGateway, [&](const auto &pending) {
            if (pending.first != helperRun || pending.second.value(u"correlation"_s).toString() != QString::fromLatin1(token))
                return false;
            if (play->rows.size() < 192) play->rows.append(pending.second);
            return true;
        });
    }
    emit changed();
}

void TimingHistory::helper(quint64 helperRun, const QJsonObject &row)
{
    const QJsonObject sanitized = muzaiten::SecretRedactor::global().redactJson(row);
    const auto token = sanitized.value(u"correlation"_s).toString().toLatin1();
    {
        const std::lock_guard lock(m_mutex);
        const auto play = std::find_if(m_plays.rbegin(), m_plays.rend(), [&](const Play &p) {
            return std::ranges::any_of(p.bindings, [&](const Binding &b) {
                return b.run == helperRun && b.token == token;
            });
        });
        if (play == m_plays.rend()) {
            // A gateway can open before the resolve reply supplies its lease identity.
            if (token.startsWith("lease-")) {
                if (m_earlyGateway.size() == 64) m_earlyGateway.pop_front();
                m_earlyGateway.emplace_back(helperRun, sanitized);
            }
            return;
        }
        if (play->rows.size() >= 192) return;
        play->rows.append(sanitized);
    }
    emit changed();
}

QJsonObject TimingHistory::playback(QString correlation, bool last) const
{
    const std::lock_guard lock(m_mutex);
    if (correlation.isEmpty() && last && !m_plays.empty())
        correlation = QString::fromLatin1(PlaybackTiming::attemptToken(m_plays.back().id));
    QJsonArray plays;
    for (const auto &play : m_plays) {
        const auto id = QString::fromLatin1(PlaybackTiming::attemptToken(play.id));
        if (!correlation.isEmpty() && correlation != id) continue;
        plays.append(QJsonObject{{u"correlation"_s, id}, {u"rows"_s, play.rows}});
    }
    return muzaiten::SecretRedactor::global().redactJson({{u"plays"_s, plays}});
}
