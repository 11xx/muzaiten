#include "reco/WeightLearnerData.h"

#include "db/SqlUtil.h"
#include "native/SqliteDb.h"
#include "reco/TrackScorer.h"
#include "reco/RadioHistory.h"

#include <QMap>
#include <QSet>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>

namespace {

QVector<TrackScorer::Component> componentsFromJson(const QByteArray &json)
{
    QVector<TrackScorer::Component> components;
    const QJsonDocument document = QJsonDocument::fromJson(json);
    if (!document.isArray()) {
        return components;
    }
    const QJsonArray array = document.array();
    components.reserve(array.size());
    for (const QJsonValue &value : array) {
        const QJsonObject object = value.toObject();
        const QString name = object.value(QStringLiteral("name")).toString();
        const QJsonValue componentValue = object.value(QStringLiteral("value"));
        if (name.isEmpty() || !componentValue.isDouble()) {
            continue;
        }
        components.push_back({name, componentValue.toDouble()});
    }
    return components;
}

} // namespace

namespace WeightLearnerData {

bool isEarlySkip(const QString &outcome, qint64 playedMs, qint64 durationMs)
{
    if (outcome != QLatin1String("skipped")) {
        return false;
    }
    const qint64 threshold = durationMs > 0 ? std::min(durationMs / 2, qint64(4 * 60 * 1000))
                                           : qint64(4 * 60 * 1000);
    return playedMs < threshold;
}

namespace {

// The play join: a pick's first radio play event inside the window.
constexpr const char *kPlayJoinSql =
    "SELECT rp.weights_json, rp.components_json, pe.outcome, pe.played_ms, pe.duration_ms "
    "FROM radio_picks rp "
    "JOIN play_events pe ON pe.id = ("
    " SELECT pe2.id FROM play_events pe2 "
    " WHERE pe2.source = 'radio' "
    "   AND pe2.track_path = rp.track_path "
    "   AND pe2.started_at >= rp.occurred_at "
    "   AND pe2.started_at <= rp.occurred_at + ? "
    " ORDER BY pe2.started_at ASC, pe2.id ASC "
    " LIMIT 1"
    ") "
    "ORDER BY rp.occurred_at ASC, rp.id ASC";

// The removal join: a pick removed from the queue unheard inside the window
// and matched by no radio play event there, so each pick yields at most one
// sample and a play always wins over a removal.
constexpr const char *kRemovalJoinSql =
    "SELECT rp.weights_json, rp.components_json "
    "FROM radio_picks rp "
    "WHERE EXISTS ("
    " SELECT 1 FROM queue_removals qr "
    " WHERE qr.was_radio_pick = 1 "
    "   AND qr.was_unheard = 1 "
    "   AND qr.track_path = rp.track_path "
    "   AND qr.occurred_at >= rp.occurred_at "
    "   AND qr.occurred_at <= rp.occurred_at + ?"
    ") AND NOT EXISTS ("
    " SELECT 1 FROM play_events pe "
    " WHERE pe.source = 'radio' "
    "   AND pe.track_path = rp.track_path "
    "   AND pe.started_at >= rp.occurred_at "
    "   AND pe.started_at <= rp.occurred_at + ?"
    ") "
    "ORDER BY rp.occurred_at ASC, rp.id ASC";

// Turns a pick's recorded weights and components into the learner's feature
// vector: each component's contribution divided by the magnitude of the weight
// that produced it, preserving negative signs on penalty components. Returns
// false, counting the reason in `result`, when the row cannot feed the fit.
bool appendSample(const QString &weightsJson,
                  const QString &componentsJson,
                  bool earlySkip,
                  double weight,
                  LoadResult &result)
{
    QString parseError;
    const TrackScorer::Weights rowWeights = TrackScorer::weightsFromJson(weightsJson.toUtf8(), &parseError);
    if (!parseError.isEmpty()) {
        ++result.skippedInvalidWeights;
        return false;
    }

    WeightLearner::Sample sample;
    sample.earlySkip = earlySkip;
    sample.weight = weight;
    const QVector<TrackScorer::Component> components = componentsFromJson(componentsJson.toUtf8());
    for (const TrackScorer::Component &component : components) {
        double componentWeight = 0.0;
        if (!WeightLearner::componentWeight(rowWeights, component.name, &componentWeight)
            || componentWeight == 0.0) {
            continue;
        }
        const double signal = component.value / std::abs(componentWeight);
        if (std::isfinite(signal)) {
            sample.features.insert(component.name, signal);
        }
    }
    if (sample.features.isEmpty()) {
        ++result.skippedNoSignals;
        return false;
    }
    result.samples.push_back(std::move(sample));
    return true;
}

} // namespace

LoadResult loadSamples(const muzaiten::native::SqliteDb &history)
{
    LoadResult result;
    if (!history.isOpen()) {
        result.error = QStringLiteral("history database is not open");
        return result;
    }

    auto plays = history.prepare(kPlayJoinSql);
    if (!plays) {
        result.error = SqlUtil::fromUtf8(plays.error());
        return result;
    }
    plays->bind(1, kJoinWindowSecs);
    while (true) {
        auto row = plays->step();
        if (!row) {
            result.error = SqlUtil::fromUtf8(row.error());
            return result;
        }
        if (!*row) break;
        const bool earlySkip = isEarlySkip(SqlUtil::columnString(*plays, 2),
                                           plays->columnInt64(3),
                                           plays->columnInt64(4));
        if (appendSample(SqlUtil::columnString(*plays, 0), SqlUtil::columnString(*plays, 1), earlySkip, 1.0, result)) {
            ++result.playSamples;
        }
    }

    auto removals = history.prepare(kRemovalJoinSql);
    if (!removals) {
        result.error = SqlUtil::fromUtf8(removals.error());
        return result;
    }
    removals->bind(1, kJoinWindowSecs);
    removals->bind(2, kJoinWindowSecs);
    while (true) {
        auto row = removals->step();
        if (!row) {
            result.error = SqlUtil::fromUtf8(row.error());
            return result;
        }
        if (!*row) break;
        if (appendSample(SqlUtil::columnString(*removals, 0), SqlUtil::columnString(*removals, 1), true, kRemovalWeight, result)) {
            ++result.removalSamples;
        }
    }
    return result;
}

LoadResult loadSamples(const muzaiten::domain::HistoryStore &history)
{
    LoadResult result;
    QHash<QString, QMap<qint64, bool>> plays;
    QHash<QString, QSet<qint64>> removals;
    const auto played = RadioHistory::visitPlays(history, [&](const RadioHistory::Play &event) {
        if (event.source != QLatin1String("radio") || event.path.isEmpty()) return;
        auto &byStart = plays[event.path];
        if (!byStart.contains(event.started))
            byStart.insert(event.started, isEarlySkip(event.outcome, event.playedMs, event.durationMs));
    });
    const auto removed = RadioHistory::visitRuntime(history, "org.muzaiten.queue-removal/1", [&](const QJsonObject &row) {
        if (!row.value(QStringLiteral("was_radio_pick")).toBool() || !row.value(QStringLiteral("was_unheard")).toBool()) return;
        const auto path = row.value(QStringLiteral("track")).toObject().value(QStringLiteral("path")).toString();
        if (!path.isEmpty()) removals[path].insert(row.value(QStringLiteral("occurred_at")).toInteger());
    });
    for (const auto *read : {&played, &removed}) {
        if (!*read) {
            result.error = QString::fromStdString(read->error().detail);
            return result;
        }
    }
    QList<QJsonObject> picks;
    const auto picked = RadioHistory::visitRuntime(history, "org.muzaiten.radio-pick/1", [&](const QJsonObject &row) {
        picks.push_back(row);
    });
    if (!picked) {
        result.error = QString::fromStdString(picked.error().detail);
        return result;
    }
    const auto stamp = [](const QJsonObject &row) { return row.value(QStringLiteral("occurred_at")).toInteger(); };
    std::stable_sort(picks.begin(), picks.end(), [&](const auto &a, const auto &b) { return stamp(a) < stamp(b); });
    QVector<QJsonObject> unheard;
    const auto sample = [&](const QJsonObject &row, bool early, double weight) {
        return appendSample(
            QString::fromUtf8(QJsonDocument(row.value(QStringLiteral("weights")).toObject()).toJson(QJsonDocument::Compact)),
            QString::fromUtf8(QJsonDocument(row.value(QStringLiteral("components")).toArray()).toJson(QJsonDocument::Compact)),
            early, weight, result);
    };
    for (const auto &pick : picks) {
        const auto path = pick.value(QStringLiteral("track")).toObject().value(QStringLiteral("path")).toString();
        if (path.isEmpty()) continue;
        const auto lower = stamp(pick);
        const auto inWindow = [&](qint64 at) {
            return at >= lower && static_cast<quint64>(at) - static_cast<quint64>(lower) <= kJoinWindowSecs;
        };
        const auto &byStart = std::as_const(plays)[path];
        const auto play = byStart.lowerBound(lower);
        if (play != byStart.cend() && inWindow(play.key())) {
            if (sample(pick, play.value(), 1.0)) ++result.playSamples;
        } else if (std::ranges::any_of(std::as_const(removals)[path], inWindow)) {
            unheard.push_back(pick);
        }
    }
    for (const auto &pick : unheard)
        if (sample(pick, true, kRemovalWeight)) ++result.removalSamples;
    return result;
}

LoadResult loadSamplesFromFile(const StoreFile &file)
{
    const QString &path = file.path();
    LoadResult result;
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts);
    if (!opened) {
        result.error = SqlUtil::fromUtf8(opened.error());
        return result;
    }
    result = loadSamples(*opened);
    opened->close();
    return result;
}

} // namespace WeightLearnerData
