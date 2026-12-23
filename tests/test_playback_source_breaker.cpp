#include "core/MediaRef.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionProcess.h"
#include "playback/PlaybackBackend.h"
#include "player/PlaybackSourceBreaker.h"
#include "player/PlayerCore.h"

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

namespace {

using namespace Qt::StringLiterals;

class BreakerFakeBackend final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
    void play(const std::string &url) override
    {
        noteTransportRequest();
        m_source = QString::fromStdString(url);
        m_state = State::Playing;
        playedUrls.push_back(m_source);
        emit firstAudioRendered(std::exchange(m_timingAttempt, 0));
    }
    void loadPaused(const std::string &url) override
    {
        noteTransportRequest();
        m_source = QString::fromStdString(url);
        m_state = State::Paused;
    }
    void prepareNext(const std::string &url) override { preparedUrls.push_back(QString::fromStdString(url)); }
    void prepareServiceOpening(const std::string &, const ServiceStreamInfo &info, bool) override
    {
        if (info.readFinished) info.readFinished();
    }
    void fetchSpeculativeOpening(const std::string &, const ServiceStreamInfo &info, SpeculativeDone done) override
    {
        if (info.readFinished) info.readFinished();
        if (done) done(true);
    }
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override
    {
        noteTransportRequest();
        m_source.clear();
        m_state = State::Stopped;
    }
    void seek(std::int64_t) override { noteTransportRequest(); }
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }

    void finishCurrent() { emit finished(); }

    QVector<QString> playedUrls;
    QVector<QString> preparedUrls;

private:
    QString m_source;
    State m_state = State::Stopped;
    quint64 m_timingAttempt = 0;
};

struct ResolveCall {
    std::string path;
    std::string extensionId;
    std::string connectionId;
    ResolvePurpose purpose;
    int depth = 0;
};

class ScriptedMediaResolver final : public MediaResolver {
public:
    std::function<Async::Result<PlayableSource>(const Track &, ResolvePurpose, int)> handler;
    std::shared_ptr<const ServiceRoutingTable> routing;
    std::unordered_map<std::string, PrefetchLimits> limitsByExtension;
    std::vector<ResolveCall> calls;
    SourceReadinessChanged readinessCallback;

    void setSourceReadinessChangedCallback(SourceReadinessChanged callback) override
    {
        readinessCallback = std::move(callback);
    }

    void emitReadiness(const std::string &extensionId, const std::string &connectionId, bool ready,
                       const std::string &code = {}, const std::string &reason = {})
    {
        if (readinessCallback) readinessCallback(extensionId, connectionId, ready, code, reason);
    }

    PrefetchLimits prefetchLimits(const Track &track) const override
    {
        if (const auto ref = MediaRef::fromUri(track.path)) {
            if (auto it = limitsByExtension.find(ref->extensionId); it != limitsByExtension.end()) {
                return it->second;
            }
        }
        return PrefetchLimits{3, 0};
    }

    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const override { return routing; }

    std::optional<ServiceRouteResult> trackRoute(
        const Track &track, ServiceRoutingTable::TrackUse use = ServiceRoutingTable::TrackUse::Playback) const override
    {
        if (routing) return routing->routeTrack(track, use);
        const auto ref = MediaRef::fromUri(track.path);
        if (!ref) return std::nullopt;
        return ServiceRouteResult{
            ServiceRouteResult::Status::Routed,
            ref->extensionId,
            track.extensionConnectionId,
            ref->extensionId,
            ref->toUri(),
            {},
            {},
        };
    }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        return resolve(track, purpose, QualityPolicy{}, std::move(done), 0);
    }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose,
                             const QualityPolicy &, Done done, std::uint64_t) override
    {
        return dispatch(track, purpose, 0, std::move(done));
    }

    Async::RequestId prefetch(const Track &track, int depth, const QualityPolicy &, Done done) override
    {
        return dispatch(track, ResolvePurpose::Prefetch, depth, std::move(done));
    }

    void cancel(Async::RequestId) override {}

    int callsForExtension(const std::string &extensionId, const std::string &connectionId = {}) const
    {
        int n = 0;
        for (const auto &c : calls) {
            if (c.extensionId == extensionId
                && (connectionId.empty() || c.connectionId == connectionId)) {
                ++n;
            }
        }
        return n;
    }

    int speculativeCallsForExtension(const std::string &extensionId) const
    {
        int n = 0;
        for (const auto &c : calls) {
            if (c.extensionId == extensionId
                && (c.purpose == ResolvePurpose::PrepareNext || c.purpose == ResolvePurpose::Prefetch)) {
                ++n;
            }
        }
        return n;
    }

private:
    Async::RequestId dispatch(const Track &track, ResolvePurpose purpose, int depth, Done done)
    {
        const Async::RequestId id = ++m_nextId;
        const auto ref = MediaRef::fromUri(track.path);
        calls.push_back({track.path, ref ? ref->extensionId : std::string{}, track.extensionConnectionId, purpose, depth});
        Async::Result<PlayableSource> res = handler
            ? handler(track, purpose, depth)
            : okSource(track);
        res.request = id;
        done(std::move(res));
        return id;
    }

    static Async::Result<PlayableSource> okSource(const Track &track)
    {
        const auto ref = MediaRef::fromUri(track.path);
        PlayableSource src;
        src.url = "https://example.invalid/stream/" + (ref ? ref->item : std::string("item"));
        src.local = false;
        src.extensionId = ref ? ref->extensionId : std::string{};
        src.connectionId = track.extensionConnectionId;
        src.mediaPath = track.path;
        src.queueOccurrenceId = track.queueOccurrenceId;
        src.representation.mode = StreamRepresentation::Mode::Ranged;
        src.representation.contentLength = 1024 * 1024;
        src.representation.identity = "rep-1";
        Async::Result<PlayableSource> out;
        out.status = Async::Status::Ok;
        out.value = std::move(src);
        return out;
    }

    Async::RequestId m_nextId = 0;
};

Track makeExtTrack(const std::string &extId, const std::string &item, const std::string &connId = "conn-1")
{
    Track t;
    t.path = MediaRef{extId, item}.toUri();
    t.title = item;
    t.extensionConnectionId = connId;
    return t;
}

Track makeLocalTrack(const std::string &path, const std::string &title)
{
    Track t;
    t.localFile = LocalFileIdentity{path};
    t.path = path;
    t.title = title;
    return t;
}

Async::Result<PlayableSource> makeOkSource(const Track &track, std::int64_t nowMs = 1000000)
{
    const auto ref = MediaRef::fromUri(track.path);
    PlayableSource src;
    src.url = "https://example.invalid/audio/" + (ref ? ref->item : std::string("item"));
    src.expiresAtMs = nowMs + 600000;
    src.local = false;
    src.extensionId = ref ? ref->extensionId : std::string{};
    src.connectionId = track.extensionConnectionId;
    src.mediaPath = track.path;
    src.queueOccurrenceId = track.queueOccurrenceId;
    src.representation.mode = StreamRepresentation::Mode::Ranged;
    src.representation.contentLength = 1024 * 1024;
    src.representation.identity = "rep-1";
    Async::Result<PlayableSource> out;
    out.status = Async::Status::Ok;
    out.value = std::move(src);
    return out;
}

Async::Result<PlayableSource> makeFailedResult(const std::string &code, const std::string &reason = {},
                                               const std::string &message = {},
                                               std::optional<std::int64_t> retryAfterMs = std::nullopt)
{
    Async::Result<PlayableSource> out;
    out.status = Async::Status::Failed;
    out.error = {code, message.empty() ? std::string("Extension playback is unavailable") : message};
    out.error.reason = reason;
    out.error.retryAfterMs = retryAfterMs;
    return out;
}

bool containsEmDash(std::string_view text)
{
    return text.find("\xe2\x80\x94") != std::string_view::npos;
}

QString writeInteractiveHelperScript(const QDir &dir);

} // namespace

class PlaybackSourceBreakerTest final : public QObject {
    Q_OBJECT

private slots:
    void breakerPolicyClassificationAndBackoffMath();
    void pureExtensionQueueThresholdsAndCursorPreservation();
    void mixedSourceQueueBypassesTrippedSourceWithZeroResolves();
    void speculativePrefetchPrepareNextAndRadioRespectOpenBreaker();
    void manualPlayAndNextRunSingleHalfOpenProbe();
    void authExpiredStopsImmediatelyAndRefreshesRouting();
    void wireReasonWordingRetryAfterAndDiagnosticsFidelity();
    void mediaResolveReadinessTripsAndRecoversEndToEnd();
    void localMissingFileSkippingRegressionPreserved();
};

namespace {

QString writeInteractiveHelperScript(const QDir &dir)
{
    const QString scriptPath = dir.filePath(u"breaker_helper.py"_s);
    QFile file(scriptPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return {};
    static const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, sys

state_dir = os.environ.get("MUZAITEN_EXTENSION_STATE_DIR", ".")
log_path = os.path.join(state_dir, "resolves.jsonl")

def send(obj):
    sys.stdout.write(json.dumps(obj, separators=(",", ":")) + "\n")
    sys.stdout.flush()

conn = None
gen = None
next_req = 1
mode = "ok"

for raw in sys.stdin:
    msg = json.loads(raw)
    mtype = msg.get("type")
    if mtype == "hello":
        send({
            "v": 1,
            "type": "hello",
            "protocol_version": 1,
            "extension": {"id": "example.breaker", "version": "1.0"},
            "capabilities": msg.get("granted", []),
        })
        if "connections" in msg.get("granted", []):
            send({
                "v": 1,
                "type": "request",
                "id": next_req,
                "method": "connections.open",
                "params": {"account": "acct-1", "name": "Breaker Test"},
                "deadline_ms": 2000,
            })
            next_req += 1
    elif mtype == "reply":
        res = msg.get("result") or {}
        if "connection" in res and "generation" in res:
            conn = res["connection"]
            gen = res["generation"]
            send({
                "v": 1,
                "type": "notify",
                "name": "status",
                "data": {"capability": "media.resolve", "state": "ready", "connection": conn, "generation": gen},
            })
    elif mtype == "request":
        rid = msg["id"]
        method = msg["method"]
        params = msg.get("params") or {}
        if method == "actions.invoke":
            cmd = (params.get("input") or {}).get("cmd", "")
            if cmd.startswith("mode:"):
                mode = cmd.split(":", 1)[1]
            elif cmd == "readiness:unavailable":
                send({
                    "v": 1,
                    "type": "notify",
                    "name": "status",
                    "data": {
                        "capability": "media.resolve",
                        "state": "unavailable",
                        "reason": "challenge_solver_unavailable",
                        "connection": conn,
                        "generation": gen,
                    },
                })
            elif cmd == "readiness:needs-sign-in":
                send({
                    "v": 1,
                    "type": "notify",
                    "name": "status",
                    "data": {
                        "capability": "media.resolve",
                        "state": "needs-sign-in",
                        "connection": conn,
                        "generation": gen,
                    },
                })
            elif cmd == "readiness:ready":
                send({
                    "v": 1,
                    "type": "notify",
                    "name": "status",
                    "data": {
                        "capability": "media.resolve",
                        "state": "ready",
                        "connection": conn,
                        "generation": gen,
                    },
                })
            res = {"kind": "message", "text": "ok"}
            if conn is not None:
                res["connection"] = conn
                res["generation"] = gen
            send({"v": 1, "type": "reply", "id": rid, "result": res})
        elif method == "media.resolve":
            with open(log_path, "a", encoding="utf-8") as lf:
                lf.write(json.dumps({"item": params.get("item"), "purpose": params.get("purpose")}) + "\n")
            if mode == "auth_expired":
                err = {"code": "auth_expired"}
                if conn is not None:
                    err["connection"] = conn
                    err["generation"] = gen
                send({"v": 1, "type": "reply", "id": rid, "error": err})
            elif mode == "upstream_reason":
                sys.stderr.write("resolve reason=upstream_request_failed secret=do_not_leak\n")
                sys.stderr.flush()
                err = {"code": "unavailable", "reason": "upstream_request_failed", "retry_after_ms": 25000}
                if conn is not None:
                    err["connection"] = conn
                    err["generation"] = gen
                send({"v": 1, "type": "reply", "id": rid, "error": err})
            elif mode == "solver_reason":
                sys.stderr.write("resolve reason=challenge_solver_unavailable https://secret.invalid/x\n")
                sys.stderr.flush()
                err = {"code": "unavailable", "reason": "challenge_solver_unavailable"}
                if conn is not None:
                    err["connection"] = conn
                    err["generation"] = gen
                send({"v": 1, "type": "reply", "id": rid, "error": err})
            elif mode == "po_token":
                err = {"code": "po_token_unavailable"}
                if conn is not None:
                    err["connection"] = conn
                    err["generation"] = gen
                send({"v": 1, "type": "reply", "id": rid, "error": err})
            elif mode == "sabr_blocked":
                err = {"code": "sabr_protection_blocked", "retry_after_ms": 40000}
                if conn is not None:
                    err["connection"] = conn
                    err["generation"] = gen
                send({"v": 1, "type": "reply", "id": rid, "error": err})
            else:
                res = {
                    "handle": {
                        "url": "https://example.invalid/stream/" + str(params.get("item", "x")),
                        "expires_at_ms": 4102444800000,
                        "report_context": {"id": "ok"},
                    }
                }
                if conn is not None:
                    res["connection"] = conn
                    res["generation"] = gen
                send({"v": 1, "type": "reply", "id": rid, "result": res})
)PY";
    file.write(script);
    file.close();
    QFile::setPermissions(scriptPath, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return scriptPath;
}

} // namespace

void PlaybackSourceBreakerTest::breakerPolicyClassificationAndBackoffMath()
{
    using enum PlaybackFailureClass;
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("auth_expired", {}), ImmediateTerminal);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("needs_sign_in", {}), ImmediateTerminal);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("choose_account", {}), ImmediateTerminal);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("extension_disabled", {}), ImmediateTerminal);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("storage_unavailable", {}), ImmediateTerminal);

    for (const std::string &code : {std::string("extension_unavailable"),
                                    std::string("extension_exited"), std::string("extension_failed_to_start")}) {
        QCOMPARE(PlaybackSourceBreaker::classifyFailure(code, {}), Systemic);
    }
    for (const std::string &reason : {std::string("challenge_solver_unavailable"), std::string("player_js_missing"),
                                      std::string("player_js_unsupported"), std::string("sig_solve_failed"),
                                      std::string("n_solve_failed"), std::string("local_storage")}) {
        QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", reason), Systemic);
    }

    QCOMPARE(PlaybackSourceBreaker::classifyFailure("sabr_protection_blocked", {}), ProtectionOrRetryHint);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("upstream_unavailable", {}, 20000), ProtectionOrRetryHint);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("po_token_unavailable", {}), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", "po_token_unavailable"), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("upstream_unavailable", {}), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", "upstream_request_failed"), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("timeout", {}), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("sabr_error", {}), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", "unexpected_response"), Transient);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("extension_busy", {}), Transient);

    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unknown_item", {}), PerItem);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", "player_declined"), PerItem);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("rendition_unavailable", "below_floor"), PerItem);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", "bad_signature_cipher"), PerItem);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("unavailable", {}), PerItem);
    QCOMPARE(PlaybackSourceBreaker::classifyFailure("resolve_failed", {}), PerItem);

    // Verify bounded exponential backoff (15s -> 45s -> 120s) and retryAfterMs floor clamping [5s, 300s].
    PlaybackSourceBreaker breaker;
    const PlaybackSourceKey key{"ext.ytm", "conn-1"};
    std::int64_t now = 100'000;

    auto out1 = breaker.recordFailure(key, "sabr_protection_blocked", {}, {}, std::nullopt, now);
    QVERIFY(out1.trippedNow && out1.open && !out1.latched);
    QCOMPARE(out1.cooldownMs, PlaybackBreakerPolicy::kBackoffTier1Ms);
    QVERIFY(breaker.isOpen(key, now + 14'999));
    QVERIFY(!breaker.isOpen(key, now + 15'000));

    // Cooldown expired -> next failure immediately re-trips at tier 2 (45s).
    now += 15'000;
    auto out2 = breaker.recordFailure(key, "timeout", {}, {}, std::nullopt, now);
    QVERIFY(out2.trippedNow && out2.open);
    QCOMPARE(out2.cooldownMs, PlaybackBreakerPolicy::kBackoffTier2Ms);
    QVERIFY(breaker.isOpen(key, now + 44'999));
    QVERIFY(!breaker.isOpen(key, now + 45'000));

    // Tier 3 caps at 120s.
    now += 45'000;
    auto out3 = breaker.recordFailure(key, "timeout", {}, {}, std::nullopt, now);
    QVERIFY(out3.trippedNow && out3.open);
    QCOMPARE(out3.cooldownMs, PlaybackBreakerPolicy::kBackoffMaxMs);

    // retryAfterMs clamped to [5s, 300s] acts as a floor.
    breaker.recordSuccess(key);
    QVERIFY(!breaker.isOpen(key, now));
    auto outHint = breaker.recordFailure(key, "upstream_unavailable", {}, {}, 600'000, now);
    QVERIFY(outHint.trippedNow);
    QCOMPARE(outHint.cooldownMs, PlaybackBreakerPolicy::kRetryAfterMaxMs);

    // po_token_unavailable is Transient: requires 2 strikes, opens with cooldown (!latched),
    // and auto-recovers once cooldown expires.
    breaker.recordSuccess(key);
    QVERIFY(!breaker.isOpen(key, now));
    auto po1 = breaker.recordFailure(key, "po_token_unavailable", {}, {}, std::nullopt, now);
    QCOMPARE(po1.failureClass, Transient);
    QVERIFY(!po1.trippedNow && !po1.open && !po1.latched);
    QVERIFY(!breaker.isOpen(key, now));
    auto po2 = breaker.recordFailure(key, "po_token_unavailable", {}, {}, std::nullopt, now);
    QCOMPARE(po2.failureClass, Transient);
    QVERIFY(po2.trippedNow && po2.open && !po2.latched);
    QCOMPARE(po2.cooldownMs, PlaybackBreakerPolicy::kBackoffTier1Ms);
    QVERIFY(breaker.isOpen(key, now + PlaybackBreakerPolicy::kBackoffTier1Ms - 1));
    QVERIFY(!breaker.isOpen(key, now + PlaybackBreakerPolicy::kBackoffTier1Ms));

    // Formatted block messages contain no em-dashes.
    const std::string msg = PlaybackSourceBreaker::formatBlockMessage(
        "YouTube Music", "unavailable", "upstream_request_failed");
    QVERIFY(!msg.empty());
    QVERIFY(!containsEmDash(msg));
    QVERIFY(msg.contains("YouTube Music"));
    QVERIFY(msg.contains("upstream request failed"));

    const std::string poMsg = PlaybackSourceBreaker::formatBlockMessage(
        "YouTube Music", "po_token_unavailable", {});
    QVERIFY(!poMsg.empty());
    QVERIFY(!containsEmDash(poMsg));
    QVERIFY(poMsg.contains("YouTube Music"));
    QVERIFY(poMsg.contains("PO token unavailable"));
}

void PlaybackSourceBreakerTest::pureExtensionQueueThresholdsAndCursorPreservation()
{
    // 1. Systemic failure trips on strike 1 (zero further resolves), cursor stays on first failed track.
    {
        ScriptedMediaResolver resolver;
        auto *backend = new BreakerFakeBackend;
        PlayerCore player(backend);
        std::int64_t clockMs = 1'000'000;
        player.setClock([&] { return clockMs; });

        resolver.handler = [&](const Track &track, ResolvePurpose, int) {
            if (track.title == "t0") return makeOkSource(track, clockMs);
            return makeFailedResult("unavailable", "challenge_solver_unavailable",
                                    "Extension playback is unavailable (challenge_solver_unavailable)");
        };
        player.setMediaResolver(&resolver);
        player.resetQueue({
            makeExtTrack("ext.ytm", "t0"),
            makeExtTrack("ext.ytm", "t1"),
            makeExtTrack("ext.ytm", "t2"),
            makeExtTrack("ext.ytm", "t3"),
        });
        muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
        player.playAt(0);
        QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
        resolver.calls.clear();

        backend->finishCurrent();
        QCOMPARE(resolver.callsForExtension("ext.ytm"), 1);
        QCOMPARE(player.queueIndex(), 1);
        QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(blocked.count(), 1);
        QVERIFY(!containsEmDash(blocked.first().first().value<std::string>()));
        QVERIFY(player.isSourceBreakerOpen("ext.ytm", "conn-1"));

        // Latched systemic breaker does NOT expire after 10 minutes of monotonic clock advance.
        clockMs += 600'000;
        QVERIFY(player.isSourceBreakerOpen("ext.ytm", "conn-1"));
    }

    // 2. Transient failure trips on strike 2, restores cursor to first failed track of the streak (index 1).
    {
        ScriptedMediaResolver resolver;
        auto *backend = new BreakerFakeBackend;
        PlayerCore player(backend);
        std::int64_t clockMs = 1'000'000;
        player.setClock([&] { return clockMs; });

        resolver.handler = [&](const Track &track, ResolvePurpose, int) {
            if (track.title == "t0") return makeOkSource(track, clockMs);
            return makeFailedResult("unavailable", "upstream_request_failed",
                                    "Extension playback is unavailable (upstream_request_failed)");
        };
        player.setMediaResolver(&resolver);
        player.resetQueue({
            makeExtTrack("ext.ytm", "t0"),
            makeExtTrack("ext.ytm", "t1"),
            makeExtTrack("ext.ytm", "t2"),
            makeExtTrack("ext.ytm", "t3"),
            makeExtTrack("ext.ytm", "t4"),
        });
        muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
        player.playAt(0);
        resolver.calls.clear();

        backend->finishCurrent();
        QCOMPARE(resolver.callsForExtension("ext.ytm"), PlaybackBreakerPolicy::kTransientStrikeThreshold);
        QCOMPARE(player.queueIndex(), 1);
        QCOMPARE(player.currentTrack().title, std::string("t1"));
        QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(blocked.count(), 1);
        QVERIFY(!containsEmDash(blocked.first().first().value<std::string>()));

        // Transient breaker expires deterministically after 15 s.
        clockMs += PlaybackBreakerPolicy::kBackoffTier1Ms - 1;
        QVERIFY(player.isSourceBreakerOpen("ext.ytm", "conn-1"));
        clockMs += 1;
        QVERIFY(!player.isSourceBreakerOpen("ext.ytm", "conn-1"));
    }

    // 3. Per-item refusal trips on strike 4, restores cursor to first failed track of streak (index 1).
    {
        ScriptedMediaResolver resolver;
        auto *backend = new BreakerFakeBackend;
        PlayerCore player(backend);
        std::int64_t clockMs = 1'000'000;
        player.setClock([&] { return clockMs; });

        resolver.handler = [&](const Track &track, ResolvePurpose, int) {
            if (track.title == "t0") return makeOkSource(track, clockMs);
            return makeFailedResult("unavailable", "player_declined",
                                    "This item is unavailable (unavailable: player_declined)");
        };
        player.setMediaResolver(&resolver);
        player.resetQueue({
            makeExtTrack("ext.ytm", "t0"),
            makeExtTrack("ext.ytm", "t1"),
            makeExtTrack("ext.ytm", "t2"),
            makeExtTrack("ext.ytm", "t3"),
            makeExtTrack("ext.ytm", "t4"),
            makeExtTrack("ext.ytm", "t5"),
            makeExtTrack("ext.ytm", "t6"),
        });
        muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
        player.playAt(0);
        resolver.calls.clear();

        backend->finishCurrent();
        QCOMPARE(resolver.callsForExtension("ext.ytm"), PlaybackBreakerPolicy::kPerItemStrikeThreshold);
        QCOMPARE(player.queueIndex(), 1);
        QCOMPARE(player.currentTrack().title, std::string("t1"));
        QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(blocked.count(), 1);
    }
}

void PlaybackSourceBreakerTest::mixedSourceQueueBypassesTrippedSourceWithZeroResolves()
{
    ScriptedMediaResolver resolver;
    auto *backend = new BreakerFakeBackend;
    PlayerCore player(backend);
    std::int64_t clockMs = 1'000'000;
    player.setClock([&] { return clockMs; });
    player.setPathResolver([](const Track &t) { return t.path; });

    resolver.handler = [&](const Track &track, ResolvePurpose, int) {
        const auto ref = MediaRef::fromUri(track.path);
        if (ref && ref->extensionId == "ext.ytm" && track.extensionConnectionId == "conn-bad"
            && track.title != "ytm-seed") {
            return makeFailedResult("unavailable", "challenge_solver_unavailable",
                                    "Extension playback is unavailable (challenge_solver_unavailable)");
        }
        return makeOkSource(track, clockMs);
    };
    player.setMediaResolver(&resolver);

    // Queue mixes broken (ext.ytm, conn-bad) with local, healthy other extension (ext.other),
    // and healthy alternate connection (ext.ytm, conn-good).
    player.resetQueue({
        makeExtTrack("ext.ytm", "ytm-seed", "conn-bad"),
        makeExtTrack("ext.ytm", "ytm-fail-1", "conn-bad"),
        makeExtTrack("ext.ytm", "ytm-bypass-2", "conn-bad"),
        makeLocalTrack("/music/local-ok.flac", "Local OK"),
        makeExtTrack("ext.ytm", "ytm-bypass-3", "conn-bad"),
        makeExtTrack("ext.other", "other-ok", "conn-other"),
        makeExtTrack("ext.ytm", "ytm-good-conn", "conn-good"),
    });

    player.playAt(0);
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    resolver.calls.clear();

    // Advance from ytm-seed -> ytm-fail-1 trips (ext.ytm, conn-bad) on strike 1,
    // bypasses ytm-bypass-2 with ZERO resolves, and plays Local OK!
    backend->finishCurrent();
    QCOMPARE(player.queueIndex(), 3);
    QCOMPARE(player.currentTrack().title, std::string("Local OK"));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(resolver.callsForExtension("ext.ytm", "conn-bad"), 1);

    // Advance from Local OK -> bypasses ytm-bypass-3 with ZERO resolves and plays other-ok!
    resolver.calls.clear();
    backend->finishCurrent();
    QCOMPARE(player.queueIndex(), 5);
    QCOMPARE(player.currentTrack().title, std::string("other-ok"));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(resolver.callsForExtension("ext.ytm", "conn-bad"), 0);
    QCOMPARE(resolver.callsForExtension("ext.other", "conn-other"), 1);

    // Advance from other-ok -> plays (ext.ytm, conn-good) because breaker is scoped by (extensionId, connectionId)!
    resolver.calls.clear();
    backend->finishCurrent();
    QCOMPARE(player.queueIndex(), 6);
    QCOMPARE(player.currentTrack().title, std::string("ytm-good-conn"));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(resolver.callsForExtension("ext.ytm", "conn-good"), 1);
    QCOMPARE(resolver.callsForExtension("ext.ytm", "conn-bad"), 0);
}

void PlaybackSourceBreakerTest::speculativePrefetchPrepareNextAndRadioRespectOpenBreaker()
{
    ScriptedMediaResolver resolver;
    auto *backend = new BreakerFakeBackend;
    PlayerCore player(backend);
    std::int64_t clockMs = 1'000'000;
    player.setClock([&] { return clockMs; });
    player.setPathResolver([](const Track &t) { return t.path; });

    resolver.handler = [&](const Track &track, ResolvePurpose, int) {
        const auto ref = MediaRef::fromUri(track.path);
        if (ref && ref->extensionId == "ext.ytm") {
            return makeFailedResult("unavailable", "challenge_solver_unavailable",
                                    "Extension playback is unavailable (challenge_solver_unavailable)");
        }
        return makeOkSource(track, clockMs);
    };
    player.setMediaResolver(&resolver);

    // Trip ext.ytm via readiness loss first.
    resolver.emitReadiness("ext.ytm", "conn-1", false, "unavailable", "challenge_solver_unavailable");
    QVERIFY(player.isSourceBreakerOpen("ext.ytm", "conn-1"));

    // 1. prepareNext and deeper prefetch issue 0 media.resolve calls while breaker is open.
    player.resetQueue({
        makeLocalTrack("/music/local-0.flac", "Local 0"),
        makeExtTrack("ext.ytm", "ytm-1"),
        makeExtTrack("ext.ytm", "ytm-2"),
    });
    player.playAt(0);
    QCoreApplication::processEvents();
    QCOMPARE(resolver.speculativeCallsForExtension("ext.ytm"), 0);
    QCOMPARE(resolver.callsForExtension("ext.ytm"), 0);

    // 2. Boot prefetch respects open breaker with 0 media.resolve calls.
    player.stop();
    player.resetQueue({makeExtTrack("ext.ytm", "boot-1")}, 0, 1);
    player.presentTrack(player.queue().front());
    player.armBootPrefetchForRestoredCurrent();
    QCoreApplication::processEvents();
    QCOMPARE(resolver.callsForExtension("ext.ytm"), 0);

    // 3. Radio / injected auto-next respects open breaker with 0 resolves, AND trips cleanly
    //    on a fresh failing radio source instead of looping 64 times.
    resolver.emitReadiness("ext.ytm", "conn-1", true);
    QVERIFY(!player.isSourceBreakerOpen("ext.ytm", "conn-1"));
    int pickSeq = 0;
    player.setRadioProvider([&](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeExtTrack("ext.ytm", "radio-" + std::to_string(++pickSeq))};
    });
    player.setRadioActive(true);
    player.resetQueue({makeLocalTrack("/music/seed.flac", "Seed")}, 0, 1);
    muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
    player.playAt(0);
    resolver.calls.clear();

    backend->finishCurrent();
    // Systemic challenge_solver_unavailable trips on strike 1 (NOT 64!) and stops with 0 further resolves.
    QCOMPARE(resolver.callsForExtension("ext.ytm"), 1);
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
    QCOMPARE(blocked.count(), 1);

    // Subsequent auto-advance into radio while breaker is open makes 0 resolves.
    resolver.calls.clear();
    player.playAt(0);
    backend->finishCurrent();
    QCOMPARE(resolver.callsForExtension("ext.ytm"), 0);
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
}

void PlaybackSourceBreakerTest::manualPlayAndNextRunSingleHalfOpenProbe()
{
    ScriptedMediaResolver resolver;
    auto *backend = new BreakerFakeBackend;
    PlayerCore player(backend);
    std::int64_t clockMs = 1'000'000;
    player.setClock([&] { return clockMs; });
    player.setPathResolver([](const Track &t) { return t.path; });

    bool extHealthy = false;
    resolver.handler = [&](const Track &track, ResolvePurpose, int) {
        if (!extHealthy) {
            return makeFailedResult("unavailable", "challenge_solver_unavailable",
                                    "Extension playback is unavailable (challenge_solver_unavailable)");
        }
        return makeOkSource(track, clockMs);
    };
    player.setMediaResolver(&resolver);

    player.resetQueue({
        makeExtTrack("ext.ytm", "t0"),
        makeExtTrack("ext.ytm", "t1"),
        makeLocalTrack("/music/local-2.flac", "Local 2"),
    });

    // Trip the breaker on ext.ytm.
    resolver.emitReadiness("ext.ytm", "conn-1", false, "unavailable", "challenge_solver_unavailable");
    QVERIFY(player.isSourceBreakerOpen("ext.ytm", "conn-1"));

    // 1. Manual playAt on tripped source runs a SINGLE half-open probe.
    //    Failure stays stopped on t0 and NEVER cascades to t1 or Local 2!
    muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
    player.playAt(0, true, false, true, /*userInitiated=*/true);
    QCOMPARE(resolver.callsForExtension("ext.ytm"), 1);
    QCOMPARE(player.queueIndex(), 0);
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
    QCOMPARE(blocked.count(), 1);
    QVERIFY(!player.playbackErrorMessage().empty());

    // 2. Manual Next onto t1 while tripped ALSO runs a single half-open probe and stays stopped on t1.
    resolver.calls.clear();
    player.next();
    QCOMPARE(resolver.callsForExtension("ext.ytm"), 1);
    QCOMPARE(player.queueIndex(), 1);
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
    QCOMPARE(blocked.count(), 2);

    // 3. When the extension recovers, manual Play succeeds, resets the breaker, and resumes normal auto-advance + prepareNext!
    extHealthy = true;
    resolver.calls.clear();
    player.playAt(0, true, false, true, /*userInitiated=*/true);
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(player.queueIndex(), 0);
    QVERIFY(!player.isSourceBreakerOpen("ext.ytm", "conn-1"));
    // prepareNext should have run for t1 now that breaker cleared!
    QVERIFY(resolver.speculativeCallsForExtension("ext.ytm") >= 1);

    backend->finishCurrent();
    QCOMPARE(player.queueIndex(), 1);
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
}

void PlaybackSourceBreakerTest::authExpiredStopsImmediatelyAndRefreshesRouting()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString helperPath = writeInteractiveHelperScript(QDir(dir.path()));
    QVERIFY(!helperPath.isEmpty());

    const QString manifestDir = dir.filePath(u"manifests"_s);
    QVERIFY(QDir().mkpath(manifestDir));
    const QString manifestPath = QDir(manifestDir).filePath(u"example.breaker.extension.json"_s);
    {
        QFile mf(manifestPath);
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QJsonObject m{
            {u"manifest_version"_s, 1},
            {u"id"_s, u"example.breaker"_s},
            {u"name"_s, u"Breaker Fixture"_s},
            {u"version"_s, u"1.0"_s},
            {u"publisher"_s, u"Test"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"actions"_s, u"media.resolve"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"connections"_s}},
            {u"services"_s, QJsonArray{u"breaker-svc"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"ctrl"_s}, {u"label"_s, u"Ctrl"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s},
            }}},
        };
        mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
    }

    QVERIFY(QDir().mkpath(dir.filePath(u"state"_s)));
    SettingsStore settings(dir.filePath(u"state/state.sqlite"_s).toStdString());
    QVERIFY(settings.isOpen());
    ExtensionHost::Paths paths{
        {manifestDir.toStdString()},
        dir.filePath(u"data"_s).toStdString(),
        dir.filePath(u"state"_s).toStdString(),
        dir.filePath(u"cache"_s).toStdString(),
        dir.filePath(u"state/extensions.sqlite"_s).toStdString(),
        dir.path().toStdString(),
        dir.filePath(u"config"_s).toStdString(),
    };
    ExtensionHost host(paths, settings);
    QVERIFY(QTest::qWaitFor([&] {
        return !host.extensions().empty()
            && muzaiten::native::getBool(host.handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
    }, 5000));
    QVERIFY2(host.setEnabled("example.breaker", true, false, {"connections"}),
             host.lastError().c_str());
    QVERIFY(muzaiten::native::getBool(host.handleIpc("extensions-connect", muzaiten::native::Json{{"id", "example.breaker"}}), "ok"));
    QVERIFY(QTest::qWaitFor([&] { return !host.activeConnectionId("example.breaker").empty(); }, 5000));
    const std::string connId = host.activeConnectionId("example.breaker");

    // Switch helper to return auth_expired on media.resolve.
    bool ctrlDone = false;
    host.invokeAction("example.breaker", "ctrl", muzaiten::native::Json{{"cmd", "mode:auth_expired"}},
                      [&](auto) { ctrlDone = true; });
    QVERIFY(QTest::qWaitFor([&] { return ctrlDone; }, 5000));

    auto *backend = new BreakerFakeBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&host.resolver());

    const Track t0 = makeExtTrack("example.breaker", "item-1", connId);
    const Track t1 = makeExtTrack("example.breaker", "item-2", connId);
    QCOMPARE(host.serviceRouting()->routeTrack(t0).status, ServiceRouteResult::Status::Routed);

    muzaiten::test::NativeSignalSpy routingSpy(host.serviceRoutingChanged);
    muzaiten::test::NativeSignalSpy blockedSpy(player.trackStartBlocked);
    muzaiten::test::NativeSignalSpy skippedSpy(player.trackStartSkipped);
    player.resetQueue({t0, t1});
    player.playAt(0);

    QVERIFY(QTest::qWaitFor([&] { return blockedSpy.count() == 1; }, 5000));
    QCOMPARE(skippedSpy.count(), 0);
    QCOMPARE(player.queueIndex(), 0);
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);

    // ExtensionHost::accountReply refreshed service routing so routeTrack() now reflects AccountNotSignedIn!
    QVERIFY(routingSpy.count() >= 1);
    QCOMPARE(host.serviceRouting()->routeTrack(t0).status, ServiceRouteResult::Status::AccountNotSignedIn);
    QCOMPARE(host.serviceRouting()->routeTrack(t1).status, ServiceRouteResult::Status::AccountNotSignedIn);

    // Verify only 1 media.resolve reached the helper (no cascade to item-2).
    QFile logFile(QDir(QString::fromStdString(paths.stateRoot)).filePath(u"example.breaker/resolves.jsonl"_s));
    QVERIFY(logFile.open(QIODevice::ReadOnly));
    const QList<QByteArray> lines = logFile.readAll().trimmed().split('\n');
    QCOMPARE(lines.size(), 1);

    bool shutdownDone = false;
    host.shutdown(std::chrono::milliseconds(2000), [&](bool) { shutdownDone = true; });
    QVERIFY(QTest::qWaitFor([&] { return shutdownDone; }, 5000));
}

void PlaybackSourceBreakerTest::wireReasonWordingRetryAfterAndDiagnosticsFidelity()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString helperPath = writeInteractiveHelperScript(QDir(dir.path()));
    QVERIFY(!helperPath.isEmpty());

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = muzaiten::native::Json::array({1});
    manifest.status.id = "example.breaker";
    manifest.status.version = "1.0";
    manifest.status.executable = helperPath.toStdString();
    manifest.status.capabilities = {"actions", "media.resolve"};
    manifest.status.granted = manifest.status.capabilities;

    auto diagnostics = std::make_shared<ExtensionDiagnostics>();
    ExtensionProcess proc(manifest, dir.filePath(u"data"_s).toStdString(), dir.filePath(u"state"_s).toStdString(),
                          dir.filePath(u"cache"_s).toStdString(), diagnostics);
    QVERIFY(proc.start());
    QVERIFY(QTest::qWaitFor([&] { return proc.ready(); }, 5000));

    auto setMode = [&](const QString &mode) {
        bool done = false;
        proc.request(1, "actions.invoke",
                     muzaiten::native::Json{{"action", "ctrl"}, {"input", muzaiten::native::Json{{"cmd", "mode:" + mode.toStdString()}}}},
                     2000, [&](auto) { done = true; });
        return QTest::qWaitFor([&] { return done; }, 5000);
    };
    auto resolveOnce = [&]() -> std::optional<Async::Result<muzaiten::native::Json>> {
        std::optional<Async::Result<muzaiten::native::Json>> out;
        proc.request(2, "media.resolve", muzaiten::native::Json{{"item", "trk-1"}, {"purpose", "play"}},
                     2000, [&](auto r) { out = std::move(r); });
        if (!QTest::qWaitFor([&] { return out.has_value(); }, 5000)) return std::nullopt;
        return out;
    };

    // 1. upstream_request_failed: structured reason preserved, accurate source-level copy, bounded retryAfterMs, secret-free stderr diagnostics.
    QVERIFY(setMode(u"upstream_reason"_s));
    const auto upRes = resolveOnce();
    QVERIFY(upRes.has_value() && !upRes->ok());
    QCOMPARE(upRes->error.code, std::string("unavailable"));
    QCOMPARE(upRes->error.reason, std::string("upstream_request_failed"));
    QCOMPARE(upRes->error.message, std::string("Extension playback is unavailable (upstream_request_failed)"));
    QCOMPARE(upRes->error.retryAfterMs, std::optional<std::int64_t>{25000});
    QVERIFY(!containsEmDash(upRes->error.message));

    // 2. challenge_solver_unavailable: accurate source-level copy.
    QVERIFY(setMode(u"solver_reason"_s));
    const auto solverRes = resolveOnce();
    QVERIFY(solverRes.has_value() && !solverRes->ok());
    QCOMPARE(solverRes->error.code, std::string("unavailable"));
    QCOMPARE(solverRes->error.reason, std::string("challenge_solver_unavailable"));
    QCOMPARE(solverRes->error.message, std::string("Extension playback is unavailable (challenge_solver_unavailable)"));

    // 3. po_token_unavailable and sabr_protection_blocked admitted directly.
    QVERIFY(setMode(u"po_token"_s));
    const auto poRes = resolveOnce();
    QVERIFY(poRes.has_value() && !poRes->ok());
    QCOMPARE(poRes->error.code, std::string("po_token_unavailable"));
    QCOMPARE(poRes->error.message, std::string("Extension playback is unavailable (po_token_unavailable)"));

    QVERIFY(setMode(u"sabr_blocked"_s));
    const auto sabrRes = resolveOnce();
    QVERIFY(sabrRes.has_value() && !sabrRes->ok());
    QCOMPARE(sabrRes->error.code, std::string("sabr_protection_blocked"));
    QCOMPARE(sabrRes->error.retryAfterMs, std::optional<std::int64_t>{40000});

    // Diagnostics captured the allowlisted reasons without leaking secrets or URLs.
    QVERIFY(QTest::qWaitFor([&] {
        const auto entries = diagnostics->entries();
        return std::ranges::find(entries, std::string_view("helper_stderr reason=upstream_request_failed")) != entries.end()
            && std::ranges::find(entries, std::string_view("helper_stderr reason=challenge_solver_unavailable")) != entries.end();
    }, 5000));
    for (const std::string &line : diagnostics->entries()) {
        QVERIFY(!line.contains("do_not_leak"));
        QVERIFY(!line.contains("secret.invalid"));
    }
    proc.stop();
}

void PlaybackSourceBreakerTest::mediaResolveReadinessTripsAndRecoversEndToEnd()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString helperPath = writeInteractiveHelperScript(QDir(dir.path()));
    QVERIFY(!helperPath.isEmpty());

    const QString manifestDir = dir.filePath(u"manifests"_s);
    QVERIFY(QDir().mkpath(manifestDir));
    const QString manifestPath = QDir(manifestDir).filePath(u"example.breaker.extension.json"_s);
    {
        QFile mf(manifestPath);
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QJsonObject m{
            {u"manifest_version"_s, 1},
            {u"id"_s, u"example.breaker"_s},
            {u"name"_s, u"Breaker Fixture"_s},
            {u"version"_s, u"1.0"_s},
            {u"publisher"_s, u"Test"_s},
            {u"executable"_s, helperPath},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"actions"_s, u"media.resolve"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"connections"_s}},
            {u"services"_s, QJsonArray{u"breaker-svc"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"ctrl"_s}, {u"label"_s, u"Ctrl"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s},
            }}},
        };
        mf.write(QJsonDocument(m).toJson(QJsonDocument::Compact));
    }

    QVERIFY(QDir().mkpath(dir.filePath(u"state"_s)));
    SettingsStore settings(dir.filePath(u"state/state.sqlite"_s).toStdString());
    QVERIFY(settings.isOpen());
    ExtensionHost::Paths paths{
        {manifestDir.toStdString()},
        dir.filePath(u"data"_s).toStdString(),
        dir.filePath(u"state"_s).toStdString(),
        dir.filePath(u"cache"_s).toStdString(),
        dir.filePath(u"state/extensions.sqlite"_s).toStdString(),
        dir.path().toStdString(),
        dir.filePath(u"config"_s).toStdString(),
    };
    ExtensionHost host(paths, settings);
    QVERIFY(QTest::qWaitFor([&] {
        return !host.extensions().empty()
            && muzaiten::native::getBool(host.handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
    }, 5000));
    QVERIFY2(host.setEnabled("example.breaker", true, false, {"connections"}),
             host.lastError().c_str());
    QVERIFY(muzaiten::native::getBool(host.handleIpc("extensions-connect", muzaiten::native::Json{{"id", "example.breaker"}}), "ok"));
    QVERIFY(QTest::qWaitFor([&] { return !host.activeConnectionId("example.breaker").empty(); }, 5000));
    const std::string connId = host.activeConnectionId("example.breaker");

    auto sendCtrl = [&](const QString &cmd) {
        bool done = false;
        host.invokeAction("example.breaker", "ctrl", muzaiten::native::Json{{"cmd", cmd.toStdString()}}, [&](auto) { done = true; });
        return QTest::qWaitFor([&] { return done; }, 5000);
    };

    auto *backend = new BreakerFakeBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&host.resolver());

    const Track t0 = makeExtTrack("example.breaker", "item-a", connId);
    const Track t1 = makeExtTrack("example.breaker", "item-b", connId);
    player.resetQueue({t0, t1});

    // Helper reports media.resolve readiness = unavailable -> trips breaker immediately!
    QVERIFY(sendCtrl(u"readiness:unavailable"_s));
    QVERIFY(QTest::qWaitFor([&] { return player.isSourceBreakerOpen("example.breaker", connId); }, 5000));

    // Attempting to resolve while readiness is unavailable is blocked immediately with ZERO wire resolves.
    muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return blocked.count() == 1; }, 5000));
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
    const QString logPath = QDir(QString::fromStdString(paths.stateRoot)).filePath(u"example.breaker/resolves.jsonl"_s);
    QVERIFY(!QFile::exists(logPath));

    // Helper reports media.resolve readiness = ready -> clears latched breaker, playback succeeds!
    QVERIFY(sendCtrl(u"readiness:ready"_s));
    QVERIFY(QTest::qWaitFor([&] { return !player.isSourceBreakerOpen("example.breaker", connId); }, 5000));
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    QCOMPARE(player.queueIndex(), 0);

    bool shutdownDone = false;
    host.shutdown(std::chrono::milliseconds(2000), [&](bool) { shutdownDone = true; });
    QVERIFY(QTest::qWaitFor([&] { return shutdownDone; }, 5000));
}

void PlaybackSourceBreakerTest::localMissingFileSkippingRegressionPreserved()
{
    auto *backend = new BreakerFakeBackend;
    PlayerCore player(backend);
    player.setPathResolver([](const Track &t) {
        return t.path.starts_with("/missing/") ? std::string{} : t.path;
    });

    // 5 missing local tracks followed by 5 playable local tracks:
    // must skip all 5 missing tracks and play the remaining 5 tracks cleanly.
    std::vector<Track> queue;
    for (int i = 0; i < 5; ++i) {
        queue.push_back(makeLocalTrack("/missing/track-" + std::to_string(i) + ".flac",
                                       "Missing " + std::to_string(i)));
    }
    for (int i = 0; i < 5; ++i) {
        queue.push_back(makeLocalTrack("/music/track-" + std::to_string(i) + ".flac",
                                       "Playable " + std::to_string(i)));
    }

    muzaiten::test::NativeSignalSpy unresolvable(player.trackUnresolvable);
    muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
    player.resetQueue(queue);
    player.playAt(0);

    QCOMPARE(unresolvable.count(), 5);
    QCOMPARE(blocked.count(), 0);
    QCOMPARE(player.queueIndex(), 5);
    QCOMPARE(player.currentTrack().title, std::string("Playable 0"));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);

    for (int i = 1; i < 5; ++i) {
        backend->finishCurrent();
        QCOMPARE(player.queueIndex(), 5 + i);
        QCOMPARE(player.currentTrack().title, "Playable " + std::to_string(i));
        QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    }

    // All-missing local queue still stops cleanly without spinning.
    std::vector<Track> allMissing;
    for (int i = 0; i < 5; ++i) {
        allMissing.push_back(makeLocalTrack("/missing/only-" + std::to_string(i) + ".flac",
                                            "Only Missing " + std::to_string(i)));
    }
    player.resetQueue(allMissing);
    player.playAt(0);
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
}

QTEST_GUILESS_MAIN(PlaybackSourceBreakerTest)
#include "test_playback_source_breaker.moc"
