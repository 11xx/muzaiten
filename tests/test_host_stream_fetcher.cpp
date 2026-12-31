#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "core/StreamRepresentation.h"
#include "core/TimingHistory.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Log.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "playback/HostStreamFetcher.h"
#include "playback/OpeningCache.h"
#include "playback/PlaybackProfileJson.h"
#include "playback/StreamByteBuffer.h"
#include "playback/StreamWatermarks.h"
#include "player/PlayerCore.h"

#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct ByteRange {
    std::int64_t first = 0;
    std::optional<std::int64_t> last;
};

std::string toLowerAscii(std::string_view sv)
{
    std::string out(sv);
    for (char &c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::optional<ByteRange> parseRangeHeader(std::string_view req)
{
    const std::string lower = toLowerAscii(req);
    const std::string_view needle = "range: bytes=";
    std::size_t pos = 0;
    while ((pos = lower.find(needle, pos)) != std::string::npos) {
        if (pos == 0 || lower[pos - 1] == '\n') {
            std::size_t p = pos + needle.size();
            std::size_t dash = lower.find('-', p);
            if (dash == std::string::npos || dash == p) return std::nullopt;
            ByteRange r;
            r.first = std::stoll(std::string(lower.substr(p, dash - p)));
            std::size_t q = dash + 1;
            std::size_t end = q;
            while (end < lower.size() && lower[end] >= '0' && lower[end] <= '9') ++end;
            if (end > q) {
                r.last = std::stoll(std::string(lower.substr(q, end - q)));
            }
            return r;
        }
        pos += needle.size();
    }
    return std::nullopt;
}

std::string toHex(std::size_t v)
{
    std::ostringstream oss;
    oss << std::hex << v;
    return oss.str();
}

struct ElapsedTimer {
    std::chrono::steady_clock::time_point t0{};
    void start() { t0 = std::chrono::steady_clock::now(); }
    std::int64_t elapsed() const
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    }
};

class OwnedTcpServer final {
public:
    bool listen(std::uint16_t port = 0) { return m_server.listen(port); }
    std::uint16_t serverPort() const { return m_server.serverPort(); }
    bool hasPendingConnections() const { return m_server.hasPendingConnections(); }
    void onNewConnection(std::function<void()> cb) { m_server.onNewConnection(std::move(cb)); }
    nt::TestSocket *nextPendingConnection()
    {
        auto sock = m_server.nextPendingConnection();
        if (!sock) return nullptr;
        auto *raw = sock.get();
        m_sockets.push_back(std::move(sock));
        return raw;
    }
    muzaiten::native::AliveToken aliveToken() const { return m_alive.token(); }

private:
    muzaiten::native::AliveGuard m_alive;
    nt::TestTcpServer m_server;
    std::vector<std::unique_ptr<nt::TestSocket>> m_sockets;
};

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string makeWebmOpusBytes(int durationSeconds, bool withCues)
{
    std::vector<std::string> args{
        "-nostdin", "-y", "-v", "error",
        "-f", "lavfi", "-i",
        "sine=frequency=440:duration=" + std::to_string(durationSeconds),
        "-c:a", "libopus", "-b:a", "96k",
    };
    if (!withCues) {
        args.push_back("-f");
        args.push_back("webm");
        args.push_back("pipe:1");
        const auto res = nt::runProcess("ffmpeg", std::move(args), 30000);
        return res.ok() ? res.stdoutData : std::string{};
    }
    nt::TempDir dir;
    if (!dir.isValid()) return {};
    const std::string outPath = dir.filePathString("out.webm");
    args.push_back("-f");
    args.push_back("webm");
    args.push_back(outPath);
    const auto res = nt::runProcess("ffmpeg", std::move(args), 30000);
    if (!res.ok()) return {};
    return nt::readFile(outPath).value_or(std::string{});
}

std::string makeDashMp4Bytes(int durationSeconds)
{
    nt::TempDir dir;
    if (!dir.isValid()) return {};
    const std::string outPath = dir.filePathString("dash.m4a");
    const auto res = nt::runProcess("ffmpeg", {
        "-nostdin", "-y", "-v", "error",
        "-f", "lavfi", "-i",
        "anoisesrc=d=" + std::to_string(durationSeconds) + ":c=pink:r=44100",
        "-c:a", "aac", "-b:a", "256k",
        "-movflags", "+dash+frag_keyframe+empty_moov",
        "-frag_duration", "5000000",
        "-f", "mp4", outPath,
    }, 30000);
    if (!res.ok()) return {};
    return nt::readFile(outPath).value_or(std::string{});
}

std::string makeToneWavBytes(double frequencyHz, int durationMs, std::uint32_t sampleRate = 8000,
                             std::uint16_t channels = 1, std::uint16_t bitsPerSample = 16)
{
    const std::uint32_t sampleCount = sampleRate * static_cast<std::uint32_t>(durationMs) / 1000;
    const std::uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);
    std::string out;
    out.reserve(44 + dataBytes);
    auto put16 = [&](std::uint16_t v) {
        out.push_back(static_cast<char>(v & 0xFFu));
        out.push_back(static_cast<char>((v >> 8) & 0xFFu));
    };
    auto put32 = [&](std::uint32_t v) {
        out.push_back(static_cast<char>(v & 0xFFu));
        out.push_back(static_cast<char>((v >> 8) & 0xFFu));
        out.push_back(static_cast<char>((v >> 16) & 0xFFu));
        out.push_back(static_cast<char>((v >> 24) & 0xFFu));
    };
    out.append("RIFF", 4);
    put32(36 + dataBytes);
    out.append("WAVEfmt ", 8);
    put32(16);
    put16(1);
    put16(channels);
    put32(sampleRate);
    put32(sampleRate * channels * (bitsPerSample / 8));
    put16(static_cast<std::uint16_t>(channels * (bitsPerSample / 8)));
    put16(bitsPerSample);
    out.append("data", 4);
    put32(dataBytes);

    constexpr double tau = 6.2831853071795864769;
    for (std::uint32_t i = 0; i < sampleCount; ++i) {
        const double phase = tau * frequencyHz * static_cast<double>(i) / static_cast<double>(sampleRate);
        const auto sample = static_cast<std::int16_t>(std::sin(phase) * 12000.0);
        for (std::uint16_t ch = 0; ch < channels; ++ch) {
            put16(static_cast<std::uint16_t>(sample));
        }
    }
    return out;
}

bool hasTimingStage(std::uint64_t attempt, std::string_view stage, std::optional<bool> expectedOk = std::nullopt)
{
    const auto plays = muzaiten::native::getArrayOrEmpty(TimingHistory::instance().playback(
        PlaybackTiming::attemptToken(attempt), false), "plays");
    if (plays.empty()) return false;
    for (const auto &row : muzaiten::native::getArrayOrEmpty(plays.front(), "rows")) {
        if (muzaiten::native::getString(row, "stage") == stage) {
            if (!expectedOk.has_value() || muzaiten::native::getBool(row, "ok") == *expectedOk) {
                return true;
            }
        }
    }
    return false;
}

struct TrackedResolver final : MediaResolver {
    std::string currentUrl;
    std::string revalidateUrl;
    StreamRepresentation representation;
    std::optional<StreamRepresentation> revalidateRepresentation;
    std::string deliveryKind = "loopback-gateway";
    int bitrateKbps = 0;
    std::int64_t durationMs = 0;
    bool requireAdmission = false;
    bool holdAdmission = false;
    AdmissionDone admission;
    int admissions = 0;
    int resolutions = 0;
    int activeReads = 0;
    int totalBegunReads = 0;
    int totalEndedReads = 0;
    std::vector<std::string> issuedLeases;
    std::vector<std::string> releasedLeases;
    std::vector<ResolvePurpose> purposes;
    bool allowBootRoute = false;
    LeaseInvalidated invalidateCb;

    std::optional<ServiceRouteResult> trackRoute(const Track &track,
        ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
    {
        if (!allowBootRoute) return std::nullopt;
        ServiceRouteResult route;
        route.status = ServiceRouteResult::Status::Routed;
        route.extensionId = "example.fetcher";
        route.connectionId = "acct-1";
        route.uri = track.path;
        return route;
    }

    void setLeaseInvalidatedCallback(LeaseInvalidated cb) override { invalidateCb = std::move(cb); }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        purposes.push_back(purpose);
        const auto id = static_cast<Async::RequestId>(++resolutions);
        PlayableSource source;
        source.url = (purpose == ResolvePurpose::Revalidate && !revalidateUrl.empty())
            ? revalidateUrl : currentUrl;
        source.local = false;
        source.deliveryKind = deliveryKind;
        source.extensionId = "example.fetcher";
        source.expiresAtMs = nowEpochMs() + 60000;
        source.representation = purpose == ResolvePurpose::Revalidate && revalidateRepresentation
            ? *revalidateRepresentation : representation;
        source.actualRendition.bitrateKbps = bitrateKbps;
        source.metadata.durationMs = durationMs;
        const std::string leaseId = "lease-" + std::to_string(id);
        source.lease = {source.extensionId, leaseId, track.queueOccurrenceId,
                        "acct-1", 1, 1, source.expiresAtMs};
        source.connectionId = "acct-1";
        source.connectionGeneration = 1;
        source.processGeneration = 1;
        issuedLeases.push_back(leaseId);
        done({id, 0, Async::Status::Ok, source, {}});
        return id;
    }

    void cancel(Async::RequestId) override {}

    void releaseLease(const MediaLease &lease) override
    {
        if (lease.valid()) releasedLeases.push_back(lease.leaseId);
    }

    std::optional<std::uint64_t> beginRead(const PlayableSource &, bool) override
    {
        ++activeReads;
        return static_cast<std::uint64_t>(++totalBegunReads);
    }

    void endRead(const std::string &, std::uint64_t) override
    {
        --activeReads;
        ++totalEndedReads;
    }

    bool requiresPlaybackAdmission(const Track &) const override { return requireAdmission; }
    void admitPlayback(const PlaybackSessionEvent &, AdmissionDone done) override
    {
        ++admissions;
        if (holdAdmission) admission = std::move(done);
        else done(true, {});
    }
};

} // namespace

class HostStreamFetcherTest final {
public:
    NT_SUITE(HostStreamFetcherTest)
        NT_CASE(canceledReaderReleasesCapacityAfterClose)
        NT_CASE(retiringFetcherDrainsCancellation)
        NT_CASE(openingCacheBudgetPriorityAndPurge)
        NT_CASE(preparedSequentialReaderIsAdopted)
        NT_CASE(closedSequentialReaderIsNotAdopted)
        NT_DATA_CASE(closedRangedReaderIsAdoptedWithItsLastPart)
        NT_CASE(rangedOpeningCacheJoinsOnlyMatchingValidator)
        NT_CASE(nextTrackUsesPreparedOpeningWithoutAnotherResolve)
        NT_DATA_CASE(bootPrefetchIsConsumedOrReleasedByPlay)
        NT_CASE(rangedBootPrefetchCachesWholeTrackWithinBudget)
        NT_CASE(closedBootSequentialReaderReResolves)
        NT_CASE(cachedRangedMismatchReResolvesFreshStream)
        NT_CASE(watermarksTimeBasedAndCapacityBounded)
        NT_CASE(watermarkBehaviorUnderDrip)
        NT_CASE(heldContinuationDetectedWhileBufferIsFull)
        NT_CASE(rangedJoinAndValidatorMismatchRefused)
        NT_CASE(hangingRangeRetryIsRepeated)
        NT_CASE(finalBufferBeforeHttpCompletionStillEndsPlayback)
        NT_CASE(concurrentSeekPushDeliversOnlyPostSeekOffsets)
        NT_CASE(deadContinuationDetectedWhilePausedAtHighWatermark)
        NT_CASE(truncatedSequentialResponseRecoversOrFailsPromptly)
        NT_CASE(sequentialSeekWithinAndBeyondBuffer)
        NT_CASE(leaseReleaseOnEveryExitPath)
        NT_CASE(noUrlOrTokenInLogsOrErrors)
        NT_CASE(loopbackProxyBypassAndAdaptiveRefusal)
        NT_CASE(profileSettingAndEnvSwitch)
        NT_CASE(sequentialWebmCuesEndOversizedAndUnindexedSeeks)
        NT_CASE(rangedFragmentedDashSeeksAfterOpeningEviction)
        NT_CASE(adoptedPreparedSessionRebindsRuntimeHooks)
        NT_CASE(seekPastEndFinishesCleanlyAndClampsWhenPaused)
        NT_CASE(unrecoverableServiceSeekEmitsExplicitErrorCode)
        NT_CASE(backwardSeekDuringReadAndSmallBufferForwardSkipNeverDropBytes)
        NT_CASE(purgeServiceOpeningsRevokesActiveRangeContinuation)
    NT_END_SUITE()

    void canceledReaderReleasesCapacityAfterClose()
    {
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        std::atomic<int> closed{-1};
        std::shared_ptr<HostStreamSession> session;
        HostStreamFetcher fetcher;
        NetworkStreamRequest request;
        request.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/held";
        request.readFinished = [&] { closed.store(session->readerOpen() ? 0 : 1); };
        session = fetcher.open(std::move(request));
        NT_TRY_VERIFY(server.hasPendingConnections());
        NT_VERIFY(session->readerOpen());
        session->cancel();
        NT_TRY_COMPARE(closed.load(), 1);
    }

    void retiringFetcherDrainsCancellation()
    {
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        std::atomic<int> completions = 0;
        std::shared_ptr<HostStreamSession> session;
        nt::TestSocket *peer = nullptr;
        {
            HostStreamFetcher fetcher;
            NetworkStreamRequest request;
            request.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/held";
            request.readFinished = [&] { ++completions; };
            session = fetcher.open(std::move(request));
            NT_TRY_VERIFY(server.hasPendingConnections());
            peer = server.nextPendingConnection();
            NT_TRY_VERIFY(peer->canReadLine());
            (void)peer->readAll();
            NT_VERIFY(session->readerOpen());
            session->cancel();
        }
        NT_VERIFY(!session->readerOpen());
        NT_COMPARE(completions.load(), 1);
        NT_TRY_VERIFY(!peer->isConnected());
    }

    void openingCacheBudgetPriorityAndPurge()
    {
        OpeningCache cache(12);
        cache.put("spec", std::string(4, 's'), "ext", "one", "ls",
                  OpeningCache::Priority::Speculative);
        cache.put("prev", std::string(4, 'p'), "ext", "one", "lp",
                  OpeningCache::Priority::Previous);
        cache.put("next", std::string(4, 'n'), "ext", "one", "ln",
                  OpeningCache::Priority::Next);
        NT_COMPARE(cache.usedBytes(), 12);
        cache.put("current", std::string(4, 'c'), "ext", "one", "lc",
                  OpeningCache::Priority::Current);
        NT_VERIFY(!cache.get("spec"));
        NT_VERIFY(cache.get("prev"));
        NT_VERIFY(cache.get("next"));
        NT_VERIFY(cache.get("current"));
        cache.setBudgetBytes(8);
        NT_VERIFY(!cache.get("prev"));
        NT_COMPARE(cache.usedBytes(), 8);
        cache.purge("ext", "one", "ln");
        NT_VERIFY(!cache.get("next"));
        NT_COMPARE(cache.usedBytes(), 4);
        cache.put("other", std::string(4, 'o'), "ext", "two", "lo",
                  OpeningCache::Priority::Speculative);
        cache.purge("ext", "one");
        NT_COMPARE(cache.usedBytes(), 4);
        NT_VERIFY(cache.get("other"));
        cache.purge("ext");
        NT_COMPARE(cache.usedBytes(), 0);
        NT_COMPARE(cache.entryCount(), std::size_t{0});
    }

    void preparedSequentialReaderIsAdopted()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        nt::TestSocket *held = nullptr;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                if (requests == 1) held = socket;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.substr(0, 12 * 16000 + 44));
                socket->flush();
            });
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/seq";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.openingKey = "seq-reader";
        info.extensionId = "example.fetcher";
        info.connectionId = "acct-1";
        info.bitrateKbps = 128;
        info.durationMs = 20000;
        backend.prepareServiceOpening(url, info, false);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.preparedServiceOpeningUsable(url), 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
        NT_COMPARE(requests, 1);
        NT_VERIFY(held && held->isConnected());

        ElapsedTimer elapsed;
        elapsed.start();
        backend.setSourceIdentity(MediaRef{"example.fetcher", "seq"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 100, 2500);
        NT_VERIFY2(elapsed.elapsed() < 1000, "Prepared reader took too long to render");
        NT_COMPARE(requests, 1);
        backend.stop();
    }

    void closedSequentialReaderIsNotAdopted()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.substr(0, 4 * 16000 + 44));
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/seq";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.openingKey = "closed-reader";
        info.extensionId = "example.fetcher";
        info.bitrateKbps = 128;
        backend.prepareServiceOpening(url, info, false);
        NT_TRY_COMPARE_WITH_TIMEOUT(requests, 1, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(!backend.preparedServiceOpeningUsable(url), 3000);
        backend.setSourceIdentity(MediaRef{"example.fetcher", "seq"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        NT_TRY_VERIFY_WITH_TIMEOUT(requests >= 2, 3000);
        backend.stop();
    }

    // The connection can end before the buffer has room for the last part. The
    // song is complete then, unless the connection broke early.
    void closedRangedReaderIsAdoptedWithItsLastPart_data()
    {
        nt::addRow("complete", true);
        nt::addRow("cut-short", false);
    }

    void closedRangedReaderIsAdoptedWithItsLastPart()
    {
        const auto complete = nt::fetch<bool>();
        const std::string wav = makeToneWavBytes(440.0, 13000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                // A repeated request for the missing end gets no answer.
                if (++requests > 1 && !complete) return;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.substr(0, complete ? wav.size() : wav.size() - 1000));
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/ranged";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.openingKey = "ranged-reader";
        info.extensionId = "example.fetcher";
        info.bitrateKbps = 128;
        info.durationMs = 13000;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = static_cast<std::int64_t>(wav.size());
        info.representation.etag = "\"v1\"";
        backend.prepareServiceOpening(url, info, false);
        NT_TRY_COMPARE_WITH_TIMEOUT(requests, 1, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
        NT_WAIT(500);
        NT_COMPARE(backend.preparedServiceOpeningUsable(url), complete);
        if (!complete) return;

        nt::SignalSpy finished(backend.finished);
        backend.setSourceIdentity(MediaRef{"example.fetcher", "ranged"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 100, 2500);
        NT_TRY_COMPARE_WITH_TIMEOUT(finished.count(), std::size_t{1}, 16000);
        NT_COMPARE(requests, 1);
    }

    void rangedOpeningCacheJoinsOnlyMatchingValidator()
    {
        for (const bool mismatch : {false, true}) {
            const std::string wav = makeToneWavBytes(440.0, 20000);
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            int initialRequests = 0;
            int rangeRequests = 0;
            std::int64_t continuationStart = -1;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string request = socket->readAll();
                    const auto range = parseRangeHeader(request);
                    if (!range) {
                        ++initialRequests;
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\n"
                                      "Accept-Ranges: bytes\r\nContent-Length: "
                                      + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                                      + wav.substr(0, 12 * 16000 + 44));
                        socket->flush();
                        return;
                    }
                    ++rangeRequests;
                    continuationStart = range->first;
                    const std::string remainder = wav.substr(continuationStart);
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\nETag: "
                                  + std::string(mismatch ? "\"other\"" : "\"v1\"")
                                  + "\r\nAccept-Ranges: bytes\r\nContent-Range: bytes "
                                  + std::to_string(continuationStart) + "-"
                                  + std::to_string(wav.size() - 1) + "/"
                                  + std::to_string(wav.size()) + "\r\nContent-Length: "
                                  + std::to_string(remainder.size()) + "\r\nConnection: close\r\n\r\n"
                                  + remainder);
                    socket->disconnectFromHost();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setServiceSourceCheck([](const std::string &) { return true; });
            const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/range";
            PlaybackBackend::ServiceStreamInfo info;
            info.deliveryKind = "loopback-gateway";
            info.openingKey = "ranged-validator";
            info.extensionId = "example.fetcher";
            info.connectionId = "acct-1";
            info.bitrateKbps = 128;
            info.durationMs = 20000;
            info.representation.mode = StreamRepresentation::Mode::Ranged;
            info.representation.contentLength = wav.size();
            info.representation.etag = "\"v1\"";
            backend.prepareServiceOpening(url, info, false);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
            backend.discardPreparedServiceOpening();
            nt::SignalSpy blocked(backend.serviceSourceOpenBlocked);
            backend.setSourceIdentity(MediaRef{"example.fetcher", "range"}.toUri(), url);
            backend.setServiceStreamInfo(url, info);
            backend.play(url);
            NT_TRY_COMPARE_WITH_TIMEOUT(rangeRequests, 1, 3000);
            NT_COMPARE(initialRequests, 1);
            NT_VERIFY(continuationStart > 100000 && continuationStart < wav.size());
            if (mismatch) {
                NT_TRY_VERIFY_WITH_TIMEOUT(!blocked.empty(), 3000);
                NT_COMPARE(backend.serviceOpeningCacheBytes(), 0);
            } else {
                NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 100, 3000);
                NT_VERIFY(blocked.empty());
            }
            backend.stop();
        }
    }

    void nextTrackUsesPreparedOpeningWithoutAnotherResolve()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        int disconnected = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onDisconnected([&] { ++disconnected; });
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.substr(0, 12 * 16000 + 44));
                socket->flush();
            });
        });
        TrackedResolver resolver;
        resolver.currentUrl = std::string(std::string("http://127.0.0.1:") + std::to_string(server.serverPort()) + std::string("/stream"));
        resolver.representation.mode = StreamRepresentation::Mode::Sequential;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track first, next;
        first.path = MediaRef{"example.fetcher", "one"}.toUri();
        next.path = MediaRef{"example.fetcher", "two"}.toUri();
        player.resetQueue({first, next});
        nt::SignalSpy rendered(backend->firstAudioRendered);
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(!rendered.empty(), 3000);
        NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 3000);
        NT_COMPARE(resolver.purposes.at(1), ResolvePurpose::PrepareNext);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->preparedServiceOpeningUsable(resolver.currentUrl), 3000);
        NT_COMPARE(requests, 2);
        const int priorRenderCount = rendered.size();
        ElapsedTimer elapsed;
        elapsed.start();
        player.next();
        NT_TRY_VERIFY_WITH_TIMEOUT(rendered.size() > priorRenderCount, 3000);
        NT_COMPARE(player.queueIndex(), 1);
        NT_COMPARE(resolver.resolutions, 2);
        NT_COMPARE(requests, 2);
        NT_VERIFY2(elapsed.elapsed() < 500, "Prepared successor missed the first-audio floor");
        player.stop();
        NT_VERIFY(!backend->hasSource());
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_TRY_COMPARE(disconnected, 2);
        NT_COMPARE(requests, 2);
        NT_TRY_COMPARE(resolver.activeReads, 0);
    }

    void bootPrefetchIsConsumedOrReleasedByPlay_data()
    {
        nt::addRow("play current", true, false);
        nt::addRow("play other", false, false);
        nt::addRow("restore paused", true, true);
    }

    void bootPrefetchIsConsumedOrReleasedByPlay()
    {
        const auto [sameTrack, restorePaused] = nt::fetch<bool, bool>();
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.substr(0, 12 * 16000 + 44));
                socket->flush();
            });
        });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/boot";
        const auto makeTrack = [](std::string item) {
            Track track;
            track.path = MediaRef{"example.fetcher", std::move(item)}.toUri();
            return track;
        };
        TrackedResolver resolver;
        resolver.currentUrl = url;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        resolver.allowBootRoute = true;
        resolver.requireAdmission = restorePaused;
        resolver.holdAdmission = restorePaused;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        const Track first = makeTrack("one");
        const Track other = makeTrack("other");
        if (sameTrack) player.resetQueue({first}, 0);
        else player.resetQueue({first, other}, 0);
        player.presentTrack(player.queue().at(0));
        player.armBootPrefetchForRestoredCurrent();
        NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 1, 3000);
        NT_COMPARE(resolver.purposes.at(0), ResolvePurpose::Prefetch);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->preparedServiceOpeningUsable(url), 3000);
        const int before = requests;
        ElapsedTimer elapsed;
        elapsed.start();
        if (restorePaused) {
            player.restoreServicePaused(0, 3000);
            NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            NT_TRY_COMPARE(backend->position(), 3000);
            NT_COMPARE(resolver.admissions, 0);
            NT_COMPARE(requests, before);
            player.play();
            player.play();
            NT_COMPARE(resolver.admissions, 1);
            NT_VERIFY(resolver.admission);
            NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            player.pause();
            resolver.admission(true, {});
            NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            player.play();
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() > 3100, 3000);
            NT_COMPARE(resolver.admissions, 1);
        } else {
            player.playAt(sameTrack ? 0 : 1);
            NT_VERIFY2(elapsed.elapsed() < 300, "An idle prefetch delayed an explicit play");
        }
        if (sameTrack) {
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 100, 3000);
            NT_COMPARE(resolver.resolutions, 1);
            // The explicit Pause releases the sink, so its next Play reopens the same lease.
            NT_COMPARE(requests, before + (restorePaused ? 1 : 0));
        } else {
            NT_TRY_VERIFY_WITH_TIMEOUT(resolver.resolutions >= 2, 3000);
            NT_COMPARE(resolver.purposes.at(1), ResolvePurpose::Play);
            NT_VERIFY(std::ranges::contains(resolver.releasedLeases, std::string("lease-1")));
            NT_TRY_VERIFY_WITH_TIMEOUT(requests > before, 3000);
        }
        player.stop();
        NT_TRY_COMPARE(resolver.activeReads, 0);
    }

    void rangedBootPrefetchCachesWholeTrackWithinBudget()
    {
        const std::string wav = makeToneWavBytes(440.0, 40000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"boot\"\r\n"
                              "Content-Length: " + std::to_string(wav.size())
                              + "\r\nConnection: close\r\n\r\n" + wav);
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/boot";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.openingKey = "whole-boot";
        info.extensionId = "example.fetcher";
        info.durationMs = 40000;
        info.bitrateKbps = 128;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = wav.size();
        info.representation.etag = "\"boot\"";
        backend.prepareServiceOpening(url, info, true);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.serviceOpeningCacheBytes(), std::int64_t(wav.size()), 3000);
        NT_COMPARE(backend.serviceOpeningCacheBudgetBytes(), 32LL * 1024 * 1024);
        backend.discardPreparedServiceOpening();
    }

    void closedBootSequentialReaderReResolves()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                              + wav.substr(0, 12 * 16000 + 44));
                socket->flush();
            });
        });
        TrackedResolver resolver;
        resolver.currentUrl = std::string(std::string("http://127.0.0.1:") + std::to_string(server.serverPort()) + std::string("/seq"));
        resolver.allowBootRoute = true;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.fetcher", "boot-seq"}.toUri();
        player.resetQueue({track}, 0);
        player.presentTrack(player.queue().at(0));
        player.armBootPrefetchForRestoredCurrent();
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->preparedServiceOpeningUsable(resolver.currentUrl), 3000);
        backend->discardPreparedServiceOpening();
        NT_VERIFY(!backend->preparedServiceOpeningUsable(resolver.currentUrl));
        player.playAt(0);
        NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 3000);
        NT_COMPARE(resolver.purposes, (std::vector<ResolvePurpose>{ResolvePurpose::Prefetch, ResolvePurpose::Play}));
        NT_TRY_VERIFY_WITH_TIMEOUT(requests >= 2, 3000);
        player.stop();
        NT_TRY_COMPARE(resolver.activeReads, 0);
    }

    void cachedRangedMismatchReResolvesFreshStream()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int oldInitial = 0, oldRanges = 0, freshInitial = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string request = socket->readAll();
                const bool fresh = request.find("GET /fresh ") != std::string::npos;
                const auto range = parseRangeHeader(request);
                if (fresh) {
                    ++freshInitial;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v2\"\r\n"
                                  "Content-Length: " + std::to_string(wav.size())
                                  + "\r\nConnection: close\r\n\r\n" + wav);
                    socket->disconnectFromHost();
                } else if (range) {
                    ++oldRanges;
                    const std::int64_t start = range->first;
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                  "ETag: \"v2\"\r\nContent-Range: bytes " + std::to_string(start)
                                  + "-" + std::to_string(wav.size() - 1) + "/"
                                  + std::to_string(wav.size()) + "\r\nContent-Length: "
                                  + std::to_string(wav.size() - start) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(start));
                    socket->disconnectFromHost();
                } else {
                    ++oldInitial;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\n"
                                  "Content-Length: " + std::to_string(wav.size())
                                  + "\r\nConnection: keep-alive\r\n\r\n"
                                  + wav.substr(0, 12 * 16000 + 44));
                    socket->flush();
                }
            });
        });
        TrackedResolver resolver;
        const std::string origin = std::string("http://127.0.0.1:") + std::to_string(server.serverPort());
        resolver.currentUrl = std::string(origin + std::string("/old"));
        resolver.revalidateUrl = std::string(origin + std::string("/fresh"));
        resolver.allowBootRoute = true;
        resolver.bitrateKbps = 128;
        resolver.durationMs = 20000;
        resolver.representation.mode = StreamRepresentation::Mode::Ranged;
        resolver.representation.contentLength = wav.size();
        resolver.representation.etag = "\"v1\"";
        resolver.revalidateRepresentation = resolver.representation;
        resolver.revalidateRepresentation->etag = "\"v2\"";
        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.fetcher", "boot-range"}.toUri();
        player.resetQueue({track}, 0);
        player.presentTrack(player.queue().at(0));
        player.armBootPrefetchForRestoredCurrent();
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->serviceOpeningCacheBytes() > 100000, 3000);
        backend->discardPreparedServiceOpening();
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(oldRanges >= 1, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(resolver.resolutions >= 3, 4000);
        NT_TRY_VERIFY_WITH_TIMEOUT(freshInitial >= 1, 4000);
        NT_COMPARE(oldInitial, 1);
        NT_COMPARE(resolver.purposes.at(2), ResolvePurpose::Revalidate);
        NT_COMPARE(player.activeSource().representation.etag, std::string("\"v2\""));
        player.stop();
        NT_TRY_COMPARE(resolver.activeReads, 0);
    }

    void initTestCase()
    {
        ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
    }

    void cleanupTestCase()
    {
        ::unsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    void watermarksTimeBasedAndCapacityBounded()
    {
        // Same seconds of playable audio correspond to completely different
        // byte counts at 128 kbps vs 1411 kbps (never fixed byte floors).
        StreamWatermarks lossy;
        lossy.setHandleHint(128, 0, 0, 0, "mp3", 0, 0);
        StreamWatermarks lossless;
        lossless.setHandleHint(1411, 0, 0, 0, "flac", 0, 0);

        NT_COMPARE(lossy.bytesPerSecond(), 16000.0);
        NT_COMPARE(lossless.bytesPerSecond(), 176375.0);
        NT_COMPARE(lossy.lowWatermarkSec(), lossless.lowWatermarkSec());
        NT_COMPARE(lossy.highWatermarkSec(), lossless.highWatermarkSec());

        // 80 KB is 5.0 s at 128 kbps (above low watermark), but only 0.45 s at 1411 kbps (below low watermark).
        NT_VERIFY(lossy.crossedLowWatermark(80000, false));
        NT_VERIFY(!lossless.crossedLowWatermark(80000, false));

        // Decoder progress refines bitrate when handle omits bitrate hints.
        StreamWatermarks unknown;
        unknown.observeDecoderProgress(0, 0);
        unknown.observeDecoderProgress(40000, 1000);
        NT_VERIFY(std::abs(unknown.bytesPerSecond() - 40000.0) < 100.0);

        // WAV header parsing derives exact container byte rate.
        const std::string wav = makeToneWavBytes(440.0, 2000, 16000, 2, 16); // 64000 bytes/s
        StreamWatermarks wavWm;
        wavWm.observeWavHeader(wav.substr(0, 64));
        NT_COMPARE(wavWm.bytesPerSecond(), 64000.0);

        // Jitter and slow drip widen watermarks upward; underrun boosts further.
        const double baseLow = lossy.lowWatermarkSec();
        const double baseHigh = lossy.highWatermarkSec();
        lossy.noteReadResumed(0);
        std::int64_t t = 0;
        for (int i = 0; i < 12; ++i) {
            t += (i % 2 == 0) ? 40 : 420; // strong jittery drip
            lossy.noteNetworkChunk(2048, t);
        }
        NT_VERIFY(lossy.jitterSec() > 0.05);
        NT_VERIFY(lossy.lowWatermarkSec() > baseLow);
        NT_VERIFY(lossy.highWatermarkSec() > baseHigh);

        const double beforeUnderrunHigh = lossy.highWatermarkSec();
        lossy.noteUnderrun(t + 50);
        NT_VERIFY(lossy.highWatermarkSec() > beforeUnderrunHigh);

        // Tight capacity budget clamps watermarks so the buffer never deadlocks.
        StreamWatermarks::Config tightCfg;
        tightCfg.capacityBytes = 256 * 1024; // 256 KiB (~1.45 s at 1411 kbps)
        StreamWatermarks tight(tightCfg);
        tight.setHandleHint(1411, 0, 0, 0, "flac", 0, 0);
        NT_VERIFY(tight.highWatermarkSec() < tight.capacitySeconds());
        NT_VERIFY(tight.lowWatermarkSec() < tight.highWatermarkSec());

        // StreamByteBuffer strictly respects capacity, dynamic growth, eviction, and opening snapshot.
        StreamByteBuffer buf(32 * 1024);
        NT_COMPARE(buf.storedBytes(), 0);
        const std::string a(16 * 1024, 'A');
        const std::string b(16 * 1024, 'B');
        const std::string c(16 * 1024, 'C');
        NT_COMPARE(buf.append(a), static_cast<std::int64_t>(a.size()));
        NT_COMPARE(buf.append(b), static_cast<std::int64_t>(b.size()));
        // Unread bytes cannot be evicted; append returns 0 at capacity.
        NT_COMPARE(buf.append(c), 0);
        NT_COMPARE(buf.storedBytes(), 32 * 1024);
        NT_COMPARE(buf.snapshotOpening(8), std::string(8, 'A'));
        // Consume 'a', making it evictable behind readOffset.
        std::int64_t off = -1;
        NT_COMPARE(buf.read(16 * 1024, &off), a);
        NT_COMPARE(off, 0);
        // Seeking back to 0 still works while 'a' is retained.
        NT_VERIFY(buf.seekWithinBuffer(0));
        NT_COMPARE(buf.read(16 * 1024, &off), a);
        // Now appending 'c' evicts 'a' behind readOffset while keeping 'b' intact.
        NT_COMPARE(buf.append(c), static_cast<std::int64_t>(c.size()));
        NT_COMPARE(buf.storedBytes(), 32 * 1024);
        NT_COMPARE(buf.windowStart(), 16 * 1024);
        NT_VERIFY(!buf.canSeekWithinBuffer(0));
        NT_COMPARE(buf.read(16 * 1024, &off), b);
        NT_COMPARE(off, 16 * 1024);
        NT_COMPARE(buf.read(16 * 1024, &off), c);
        NT_COMPARE(off, 32 * 1024);
    }

    void watermarkBehaviorUnderDrip()
    {
        // 15 s of 8 kHz 16-bit mono WAV = 16000 bytes/s (~240 KB total).
        const std::string wav = makeToneWavBytes(440.0, 15000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n");
                // Deliver immediately enough for preroll (4 KiB), then drip with jittery gaps.
                socket->write(wav.substr(0, 4096));
                socket->flush();
                auto offset = std::make_shared<std::size_t>(4096);
                auto step = std::make_shared<int>(0);
                auto tok = server.aliveToken();
                auto tick = std::make_shared<std::function<void()>>();
                *tick = [socket, wav, offset, step, tok, tick]() {
                    if (!tok.alive()) return;
                    if (!socket->isConnected() || *offset >= wav.size()) {
                        socket->disconnectFromHost();
                        return;
                    }
                    const std::size_t chunk = std::min<std::size_t>(8192, wav.size() - *offset);
                    socket->write(wav.substr(*offset, chunk));
                    socket->flush();
                    *offset += chunk;
                    ++(*step);
                    // Alternating short/long intervals create measurable delivery jitter while staying above realtime.
                    const int delayMs = (*step % 2 == 0) ? 15 : 140;
                    muzaiten::native::EventLoop::requireCurrent().scheduleAfter(
                        std::chrono::milliseconds(delayMs), [tick] { (*tick)(); });
                };
                muzaiten::native::EventLoop::requireCurrent().scheduleAfter(
                    std::chrono::milliseconds(40), [tick] { (*tick)(); });
            });
        });

        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = nt::makeScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        // Tight 128 KiB buffer capacity (~8 s of 16 KB/s WAV) proves capacity bounding and high-watermark pause.
        backend.setStreamBufferCapacityOverride(128 * 1024);
        backend.setServiceSourceCheck([](const std::string &) { return true; });

        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/drip";
        const auto attempt = PlaybackTiming::request();
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{"example.drip", "song"}.toUri(), url);

        ElapsedTimer startTimer;
        startTimer.start();
        backend.play(url);

        // Playback starts as soon as preroll is possible — well before high watermark (~7.2 s) fills.
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        const auto statsAtStart = backend.activeHostStreamStats();
        NT_VERIFY(statsAtStart.has_value());
        NT_VERIFY(statsAtStart->bufferedSeconds < statsAtStart->highWatermarkSec);
        NT_VERIFY(statsAtStart->storedBytes <= 128 * 1024);

        // Observe jitter adaptation and low-watermark crossing while drip continues.
        NT_TRY_VERIFY_WITH_TIMEOUT(hasTimingStage(attempt, "fetcher-low-watermark", true), 5000);
        NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
            const auto st = backend.activeHostStreamStats();
            return st.has_value() && st->jitterSec > 0.01 && st->storedBytes <= 128 * 1024;
        }(), 5000);

        const auto midStats = backend.activeHostStreamStats();
        NT_VERIFY(midStats.has_value());
        NT_VERIFY(std::abs(midStats->bytesPerSecond - 16000.0) < 10.0);
        NT_VERIFY(midStats->storedBytes <= 128 * 1024);
        NT_VERIFY(midStats->highWatermarkSec < (128.0 * 1024.0 / 16000.0));
        NT_VERIFY(hasTimingStage(attempt, "first-audio-rendered", true));

        backend.stop();
    }

    void heldContinuationDetectedWhileBufferIsFull()
    {
        // 20 s WAV (320 KB). Server sends 8.5 seconds (136 KB) immediately — well
        // above low watermark (3.5 s) and below high watermark (10 s) — then holds!
        const std::string wav = makeToneWavBytes(520.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        nt::TestSocket * heldSocket;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            heldSocket = socket;
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.substr(0, 64044));
                socket->flush();
                const auto tok = server.aliveToken();
                muzaiten::native::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(70),
                    [socket, tok, &wav] { if (tok.alive()) socket->write(wav.substr(64044, 32000)); });
                muzaiten::native::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(150),
                    [socket, tok, &wav] { if (tok.alive()) socket->write(wav.substr(96044, 40000)); });
            });
        });

        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = nt::makeScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setContinuationStallTimeoutMs(450);
        backend.setServiceSourceCheck([](const std::string &) { return true; });

        nt::SignalSpy continuationStalled(backend.serviceContinuationStalled);
        nt::SignalSpy deliveryStalled(backend.serviceDeliveryStalled);

        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/held";
        const auto attempt = PlaybackTiming::request();
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{"example.held", "song"}.toUri(), url);
        backend.play(url);

        // Continuation stall must surface quickly WHILE the buffer is still full and audio is still playing!
        NT_TRY_COMPARE_WITH_TIMEOUT(continuationStalled.size(), 1, 3000);
        NT_COMPARE(deliveryStalled.size(), 0);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        NT_VERIFY(hasTimingStage(attempt, "fetcher-continuation-stalled", false));

        const auto st = backend.activeHostStreamStats();
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->continuationState, StreamContinuationState::Stalled);
        // Still multiple seconds buffered ahead when the dead continuation surfaced!
        NT_VERIFY(st->bufferedSeconds >= 2.0);
        NT_VERIFY(backend.position() < 3000);

        // Unblocking the gateway recovers the stream without interrupting playback.
        // Because 11.5 s remain, the fetcher either resumes into high-watermark pause or completes.
        NT_VERIFY(heldSocket != nullptr);
        heldSocket->write(wav.substr(136044));
        heldSocket->flush();
        heldSocket->disconnectFromHost();

        NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
            const auto after = backend.activeHostStreamStats();
            return after.has_value()
                && after->totalBytesReceived > 136044
                && (after->continuationState == StreamContinuationState::Active
                    || after->continuationState == StreamContinuationState::PausedAtHighWatermark
                    || after->continuationState == StreamContinuationState::Completed);
        }(), 3000);
        NT_COMPARE(deliveryStalled.size(), 0);
        backend.stop();
    }

    void rangedJoinAndValidatorMismatchRefused()
    {
        const std::string payload = makeToneWavBytes(660.0, 4000); // 64044 bytes
        const std::int64_t splitOffset = 16044;

        // A. Byte-exact ranged join with strong ETag after initial connection drops mid-body.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            int rangeRequests = 0;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    const auto range = parseRangeHeader(req);
                    if (range) {
                        ++rangeRequests;
                        const std::int64_t start = range->first;
                        const std::string tail = payload.substr(static_cast<std::size_t>(start));
                        socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                      "ETag: \"exact-v1\"\r\nContent-Range: bytes "
                                      + std::to_string(start) + "-" + std::to_string(payload.size() - 1)
                                      + "/" + std::to_string(payload.size()) + "\r\nContent-Length: "
                                      + std::to_string(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"exact-v1\"\r\n"
                                      "Content-Length: " + std::to_string(payload.size())
                                      + "\r\nConnection: close\r\n\r\n" + payload.substr(0, splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/etag";
            req.deliveryKind = "loopback-gateway";
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            req.representation.etag = "\"exact-v1\"";
            auto session = fetcher.open(std::move(req));

            NT_TRY_VERIFY_WITH_TIMEOUT(session->stats().eof, 3000);
            NT_VERIFY(rangeRequests >= 1);
            std::string joined;
            while (true) {
                const std::string part = session->readBytes(16384);
                if (part.empty()) break;
                joined.append(part);
            }
            NT_COMPARE(joined, payload);
        }

        // B. Byte-exact ranged join with X-Muzaiten-Representation-Id.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            int rangeRequests = 0;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    const auto range = parseRangeHeader(req);
                    if (range) {
                        ++rangeRequests;
                        const std::int64_t start = range->first;
                        const std::string tail = payload.substr(static_cast<std::size_t>(start));
                        socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                      "X-Muzaiten-Representation-Id: rep_abc.123\r\nContent-Range: bytes "
                                      + std::to_string(start) + "-" + std::to_string(payload.size() - 1)
                                      + "/" + std::to_string(payload.size()) + "\r\nContent-Length: "
                                      + std::to_string(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\n"
                                      "X-Muzaiten-Representation-Id: rep_abc.123\r\nContent-Length: "
                                      + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n"
                                      + payload.substr(0, splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/repid";
            req.deliveryKind = "loopback-gateway";
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            req.representation.identity = "rep_abc.123";
            auto session = fetcher.open(std::move(req));

            NT_TRY_VERIFY_WITH_TIMEOUT(session->stats().eof, 3000);
            NT_VERIFY(rangeRequests >= 1);
            std::string joined;
            while (true) {
                const std::string part = session->readBytes(16384);
                if (part.empty()) break;
                joined.append(part);
            }
            NT_COMPARE(joined, payload);
        }

        // C. Validator mismatch (changed ETag, wrong total, wrong status 200) refuses join with 0 mismatched bytes appended.
        for (const std::string &badContinuationHeaders : {
                 std::string("HTTP/1.1 206 Partial Content\r\nETag: \"changed-v2\"\r\nContent-Range: bytes "
                            + std::to_string(splitOffset) + "-" + std::to_string(payload.size() - 1)
                            + "/" + std::to_string(payload.size())),
                 std::string("HTTP/1.1 206 Partial Content\r\nETag: \"exact-v1\"\r\nContent-Range: bytes "
                            + std::to_string(splitOffset) + "-" + std::to_string(payload.size() - 1)
                            + "/" + std::to_string(payload.size() + 10)),
                 std::string("HTTP/1.1 200 OK\r\nETag: \"exact-v1\""),
             }) {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    if (toLowerAscii(req).find("\nrange:") != std::string::npos) {
                        const std::string badBody(payload.size() - splitOffset, 'Z');
                        socket->write(badContinuationHeaders + "\r\nContent-Length: "
                                      + std::to_string(badBody.size()) + "\r\nConnection: close\r\n\r\n" + badBody);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nETag: \"exact-v1\"\r\nContent-Length: "
                                      + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n"
                                      + payload.substr(0, splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            std::atomic<bool> rejected{false};
            NetworkStreamRequest req;
            req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/mismatch";
            req.deliveryKind = "loopback-gateway";
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            req.representation.etag = "\"exact-v1\"";
            req.continuationRejected = [&](const std::string &) { rejected.store(true); };
            auto session = fetcher.open(std::move(req));

            NT_TRY_VERIFY_WITH_TIMEOUT(rejected.load(), 3000);
            const auto st = session->stats();
            NT_COMPARE(st.continuationState, StreamContinuationState::Rejected);
            // Only the opening bytes before splitOffset were ever accepted; 0 corrupt bytes joined!
            NT_COMPARE(st.windowEnd, splitOffset);
            NT_VERIFY(!st.eof);
        }

        // D. Ranged handle naming ETag or representation_id refuses an initial 200 that omits
        // the validator even when a later 206 continuation would echo it.
        for (const bool useEtag : {true, false}) {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            int rangeRequests = 0;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    if (toLowerAscii(req).find("\nrange:") != std::string::npos) {
                        ++rangeRequests;
                        const std::string tail = payload.substr(static_cast<std::size_t>(splitOffset));
                        const std::string validatorHdr = useEtag
                            ? std::string("ETag: \"exact-v1\"\r\n")
                            : std::string("X-Muzaiten-Representation-Id: rep_abc.123\r\n");
                        socket->write("HTTP/1.1 206 Partial Content\r\n" + validatorHdr
                                      + "Content-Range: bytes " + std::to_string(splitOffset) + "-"
                                      + std::to_string(payload.size() - 1) + "/"
                                      + std::to_string(payload.size()) + "\r\nContent-Length: "
                                      + std::to_string(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                    } else {
                        // Missing ETag / X-Muzaiten-Representation-Id on initial 200 OK.
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n"
                                      + payload.substr(0, splitOffset));
                    }
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            std::atomic<bool> failed{false};
            NetworkStreamRequest req;
            req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/missing-init-validator";
            req.deliveryKind = "loopback-gateway";
            req.representation.mode = StreamRepresentation::Mode::Ranged;
            req.representation.contentLength = payload.size();
            if (useEtag) req.representation.etag = "\"exact-v1\"";
            else req.representation.identity = "rep_abc.123";
            req.fatalError = [&](const std::string &) { failed.store(true); };
            auto session = fetcher.open(std::move(req));

            NT_TRY_VERIFY_WITH_TIMEOUT(failed.load(), 3000);
            const auto st = session->stats();
            NT_COMPARE(st.continuationState, StreamContinuationState::Failed);
            NT_COMPARE(st.windowEnd, std::int64_t{0});
            NT_COMPARE(rangeRequests, 0);
        }
    }

    // The stream goes quiet, and so does the first request for the rest of it.
    void hangingRangeRetryIsRepeated()
    {
        const std::string payload(200000, 'x');
        constexpr std::int64_t splitOffset = 80000;
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int rangeRequests = 0;
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                if (!parseRangeHeader(req)) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\nContent-Length: "
                                  + std::to_string(payload.size()) + "\r\n\r\n" + payload.substr(0, splitOffset));
                    return;
                }
                if (++rangeRequests == 1) return;
                const std::string tail = payload.substr(static_cast<std::size_t>(splitOffset));
                socket->write("HTTP/1.1 206 Partial Content\r\nETag: \"v1\"\r\nContent-Range: bytes "
                              + std::to_string(splitOffset) + "-" + std::to_string(payload.size() - 1) + "/"
                              + std::to_string(payload.size()) + "\r\nContent-Length: "
                              + std::to_string(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                socket->disconnectFromHost();
            });
        });

        HostStreamFetcher fetcher;
        std::atomic<int> stalls{0};
        NetworkStreamRequest req;
        req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/quiet";
        req.deliveryKind = "loopback-gateway";
        req.representation.mode = StreamRepresentation::Mode::Ranged;
        req.representation.contentLength = payload.size();
        req.representation.etag = "\"v1\"";
        req.continuationStallTimeoutMs = 300;
        req.continuationStalled = [&](bool) { ++stalls; };
        auto session = fetcher.open(std::move(req));

        NT_TRY_COMPARE_WITH_TIMEOUT(rangeRequests, 2, 4000);
        NT_TRY_VERIFY_WITH_TIMEOUT(session->stats().eof, 3000);
        NT_COMPARE(session->stats().windowEnd, static_cast<std::int64_t>(payload.size()));
        NT_COMPARE(stalls.load(), 1);
    }

    void finalBufferBeforeHttpCompletionStillEndsPlayback()
    {
        gst_init(nullptr, nullptr);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        NetworkStreamRequest req;
        req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/short";
        req.deliveryKind = "loopback-gateway";
        req.representation.contentLength = 1024;
        HostStreamFetcher fetcher;
        auto session = fetcher.open(std::move(req));
        NT_TRY_VERIFY(server.hasPendingConnections());
        auto *socket = server.nextPendingConnection();
        NT_TRY_VERIFY(socket->canReadLine());
        (void)socket->readAll();

        auto *pipeline = gst_pipeline_new("delayed-http-completion");
        auto *source = gst_element_factory_make("appsrc", "src");
        auto *sink = gst_element_factory_make("fakesink", "sink");
        NT_VERIFY(pipeline && source && sink);
        gst_bin_add_many(GST_BIN(pipeline), source, sink, nullptr);
        std::atomic<bool> rendered = false;
        const auto cleanup = nt::makeScopeGuard([&] {
            gst_element_set_state(pipeline, GST_STATE_NULL);
            session->detachAppsrc();
            gst_object_unref(pipeline);
        });
        NT_VERIFY(gst_element_link(source, sink));
        g_object_set(sink, "signal-handoffs", TRUE, nullptr);
        g_signal_connect(sink, "handoff", G_CALLBACK(+[](GstElement *, GstBuffer *, GstPad *, gpointer data) {
            static_cast<std::atomic<bool> *>(data)->store(true);
        }), &rendered);
        session->attachAppsrc(source);
        gst_element_set_state(pipeline, GST_STATE_PLAYING);

        // Deliver every declared byte but hold the HTTP terminator until the
        // sink consumes the buffer. Only the fetcher can finish this stream.
        socket->write("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n400\r\n"
                      + std::string(1024, 'x') + "\r\n");
        socket->flush();
        NT_TRY_VERIFY(rendered.load());
        NT_VERIFY(!session->stats().eof);
        socket->write("0\r\n\r\n");
        socket->disconnectFromHost();
        NT_TRY_VERIFY(session->stats().eof);
        auto *bus = gst_element_get_bus(pipeline);
        auto *eos = gst_bus_timed_pop_filtered(bus, GST_SECOND, GST_MESSAGE_EOS);
        gst_object_unref(bus);
        NT_VERIFY(eos);
        gst_message_unref(eos);
    }

    void concurrentSeekPushDeliversOnlyPostSeekOffsets()
    {
        gst_init(nullptr, nullptr);
        constexpr std::int64_t kTotalBytes = 512 * 1024;
        std::string payload(static_cast<std::size_t>(kTotalBytes), '\0');
        for (std::int64_t off = 0; off < kTotalBytes; off += 4) {
            const std::uint32_t word = static_cast<std::uint32_t>(off / 4);
            payload[static_cast<std::size_t>(off + 0)] = static_cast<char>((word >> 24) & 0xFF);
            payload[static_cast<std::size_t>(off + 1)] = static_cast<char>((word >> 16) & 0xFF);
            payload[static_cast<std::size_t>(off + 2)] = static_cast<char>((word >> 8) & 0xFF);
            payload[static_cast<std::size_t>(off + 3)] = static_cast<char>(word & 0xFF);
        }

        // Stream rapidly in 4 KiB chunks so the fetcher worker continuously pushes to appsrc
        // while the main thread executes concurrent flushing seeks.
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                              + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n"
                              + payload.substr(0, 131072));
                socket->flush();
                auto sent = std::make_shared<std::int64_t>(131072);
                auto tok = server.aliveToken();
                auto timerId = std::make_shared<muzaiten::native::EventLoop::TimerId>(0);
                *timerId = muzaiten::native::EventLoop::requireCurrent().scheduleEvery(
                    std::chrono::milliseconds(1), [socket, &payload, sent, tok, timerId]() {
                        if (!tok.alive()) {
                            muzaiten::native::EventLoop::requireCurrent().cancelTimer(*timerId);
                            return;
                        }
                        if (!socket->isConnected() || static_cast<std::size_t>(*sent) >= payload.size()) {
                            muzaiten::native::EventLoop::requireCurrent().cancelTimer(*timerId);
                            socket->disconnectFromHost();
                            return;
                        }
                        const std::int64_t n = std::min<std::int64_t>(4096, static_cast<std::int64_t>(payload.size()) - *sent);
                        socket->write(payload.substr(static_cast<std::size_t>(*sent), static_cast<std::size_t>(n)));
                        socket->flush();
                        *sent += n;
                    });
            });
        });

        HostStreamFetcher fetcher;
        NetworkStreamRequest req;
        req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/seek-race";
        req.deliveryKind = "loopback-gateway";
        req.representation.mode = StreamRepresentation::Mode::Sequential;
        req.bitrateKbps = 4096;
        auto session = fetcher.open(std::move(req));
        NT_TRY_VERIFY_WITH_TIMEOUT(session->stats().windowEnd >= 131072, 3000);

        GstElement *pipeline = gst_pipeline_new("seek-push-race");
        GstElement *appsrc = gst_element_factory_make("appsrc", "src");
        GstElement *sink = gst_element_factory_make("fakesink", "sink");
        NT_VERIFY(pipeline != nullptr && appsrc != nullptr && sink != nullptr);
        g_object_set(G_OBJECT(sink), "sync", FALSE, nullptr);
        gst_bin_add_many(GST_BIN(pipeline), appsrc, sink, nullptr);
        NT_VERIFY(gst_element_link(appsrc, sink));

        session->attachAppsrc(appsrc);

        struct Observer {
            std::mutex mutex;
            std::int64_t expectedNextOffset = -1;
            int segmentsObserved = 0;
            int buffersVerified = 0;
            int offsetMismatches = 0;
            int payloadMismatches = 0;
            std::int64_t firstMismatchGot = -1;
            std::int64_t firstMismatchExpected = -1;
            const std::string *payload = nullptr;
        } obs;
        obs.payload = &payload;

        GstPad *sinkPad = gst_element_get_static_pad(sink, "sink");
        NT_VERIFY(sinkPad != nullptr);
        gst_pad_add_probe(
            sinkPad,
            static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
            +[](GstPad *, GstPadProbeInfo *info, gpointer data) -> GstPadProbeReturn {
                auto *o = static_cast<Observer *>(data);
                const GstPadProbeType t = GST_PAD_PROBE_INFO_TYPE(info);
                if ((t & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) != 0) {
                    GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
                    if (ev != nullptr && GST_EVENT_TYPE(ev) == GST_EVENT_SEGMENT) {
                        const GstSegment *seg = nullptr;
                        gst_event_parse_segment(ev, &seg);
                        if (seg != nullptr && seg->format == GST_FORMAT_BYTES) {
                            std::lock_guard lock(o->mutex);
                            o->expectedNextOffset = static_cast<std::int64_t>(seg->start);
                            ++o->segmentsObserved;
                        }
                    }
                } else if ((t & GST_PAD_PROBE_TYPE_BUFFER) != 0) {
                    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
                    if (buf != nullptr) {
                        const std::int64_t off = static_cast<std::int64_t>(GST_BUFFER_OFFSET(buf));
                        const std::int64_t sz = static_cast<std::int64_t>(gst_buffer_get_size(buf));
                        std::lock_guard lock(o->mutex);
                        if (o->expectedNextOffset >= 0) {
                            if (off != o->expectedNextOffset) {
                                if (o->offsetMismatches == 0) {
                                    o->firstMismatchGot = off;
                                    o->firstMismatchExpected = o->expectedNextOffset;
                                }
                                ++o->offsetMismatches;
                            } else if (sz >= 4 && off + sz <= o->payload->size()) {
                                GstMapInfo map{};
                                if (gst_buffer_map(buf, &map, GST_MAP_READ)) {
                                    if (std::memcmp(map.data,
                                                    o->payload->data() + off,
                                                    static_cast<size_t>(std::min<std::int64_t>(sz, 64))) != 0) {
                                        ++o->payloadMismatches;
                                    }
                                    gst_buffer_unmap(buf, &map);
                                }
                            }
                            o->expectedNextOffset = off + sz;
                            ++o->buffersVerified;
                        }
                    }
                }
                return GST_PAD_PROBE_OK;
            },
            &obs, nullptr);
        gst_object_unref(sinkPad);

        gst_element_set_state(pipeline, GST_STATE_PLAYING);
        NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
            std::lock_guard lock(obs.mutex);
            return obs.buffersVerified >= 4;
        }(), 3000);

        const std::vector<std::int64_t> targets = {
            65536, 4096, 98304, 16384, 114688, 0, 81920, 32768, 122880, 8192,
            49152, 106496, 24576, 73728, 12288, 90112, 40960, 118784, 20480, 57344
        };
        for (const std::int64_t target : targets) {
            int segsBefore = 0;
            {
                std::lock_guard lock(obs.mutex);
                segsBefore = obs.segmentsObserved;
            }
            NT_VERIFY(gst_element_seek_simple(pipeline, GST_FORMAT_BYTES, GST_SEEK_FLAG_FLUSH, target));
            NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
                std::lock_guard lock(obs.mutex);
                return obs.segmentsObserved > segsBefore && obs.expectedNextOffset > target;
            }(), 3000);
        }

        session->detachAppsrc();
        gst_element_set_state(pipeline, GST_STATE_NULL);
        gst_object_unref(pipeline);
        session->cancel();

        std::lock_guard lock(obs.mutex);
        NT_VERIFY(obs.segmentsObserved >= targets.size());
        NT_VERIFY(obs.buffersVerified >= targets.size());
        NT_VERIFY2(obs.offsetMismatches == 0,
                 ("Offset mismatch after seek: got " + std::to_string(obs.firstMismatchGot)
                  + " expected " + std::to_string(obs.firstMismatchExpected)
                  + " (total mismatches " + std::to_string(obs.offsetMismatches) + ")").c_str());
        NT_COMPARE(obs.payloadMismatches, 0);
    }

    void deadContinuationDetectedWhilePausedAtHighWatermark()
    {
        const std::string wav = makeToneWavBytes(520.0, 30000); // 480,044 bytes (16 KB/s)

        // A. Healthy server fills past the 10 s high watermark and fills the 64 KiB
        // worker read buffer: intentional backpressure must NOT be reported as a stall.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            nt::TestSocket * openSocket;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                openSocket = socket;
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    // Send 18 s (288 KB): fills the 10 s high watermark (160 KB) plus > 64 KiB
                    // into the worker read buffer, keeping the socket healthy and open.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(0, 288044));
                    socket->flush();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setContinuationStallTimeoutMs(350);
            backend.setServiceSourceCheck([](const std::string &) { return true; });
            nt::SignalSpy stalled(backend.serviceContinuationStalled);

            const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/backpressure";
            backend.setSourceIdentity(MediaRef{"example.hwm", "bp"}.toUri(), url);
            backend.play(url);

            NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
                const auto st = backend.activeHostStreamStats();
                return st.has_value() && st->pausedAtHighWatermark;
            }(), 4000);

            NT_WAIT(800);
            NT_COMPARE(stalled.size(), 0);
            backend.stop();
        }

        // B. Silent hold right after filling the 10 s high watermark (the 64 KiB worker
        // buffer is not full): stall surfaces promptly while paused at high watermark.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    // Send 13.0 s (208 KB): after GStreamer preroll pulls ~2 s, > 10 s remains
                    // buffered ahead (triggering pausedAtHighWatermark) while < 64 KiB sits in reply.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(0, 208044));
                    socket->flush();
                });
            });

            const bool previousCollecting = PlaybackTiming::collecting;
            PlaybackTiming::collecting = true;
            const auto restoreCollecting = nt::makeScopeGuard([previousCollecting] {
                PlaybackTiming::collecting = previousCollecting;
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setContinuationStallTimeoutMs(400);
            backend.setServiceSourceCheck([](const std::string &) { return true; });
            nt::SignalSpy stalled(backend.serviceContinuationStalled);

            const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/hwm-hold";
            const auto attempt = PlaybackTiming::request();
            backend.setTimingAttempt(attempt);
            backend.setSourceIdentity(MediaRef{"example.hwm", "hold"}.toUri(), url);
            backend.play(url);

            NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
                const auto st = backend.activeHostStreamStats();
                return st.has_value() && st->pausedAtHighWatermark;
            }(), 4000);
            NT_TRY_COMPARE_WITH_TIMEOUT(stalled.size(), 1, 2500);
            NT_COMPARE(std::get<0>(stalled.first()), false);
            NT_VERIFY(hasTimingStage(attempt, "fetcher-continuation-stalled", false));
            const auto st = backend.activeHostStreamStats();
            NT_VERIFY(st.has_value());
            NT_VERIFY(st->bufferedSeconds >= 5.0);
            backend.stop();
        }

        // C. Premature socket close while paused at high watermark (even with > 64 KiB
        // sitting unread in the worker buffer): dead continuation surfaces immediately as terminal.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            nt::TestSocket * peerSocket;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                peerSocket = socket;
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    // Send 16 s (256 KB) of a 30 s (480 KB) track to engage backpressure at high watermark.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(0, 256044));
                    socket->flush();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend.setContinuationStallTimeoutMs(2500);
            backend.setServiceSourceCheck([](const std::string &) { return true; });
            nt::SignalSpy stalled(backend.serviceContinuationStalled);
            nt::SignalSpy errors(backend.errorOccurred);

            const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/hwm-close";
            backend.setSourceIdentity(MediaRef{"example.hwm", "close"}.toUri(), url);
            backend.play(url);

            NT_TRY_VERIFY_WITH_TIMEOUT([&]() {
                const auto st = backend.activeHostStreamStats();
                return st.has_value() && st->pausedAtHighWatermark;
            }(), 4000);
            NT_COMPARE(stalled.size(), 0);
            NT_VERIFY(peerSocket != nullptr);
            peerSocket->disconnectFromHost();

            NT_TRY_COMPARE_WITH_TIMEOUT(stalled.size(), 1, 2000);
            NT_COMPARE(std::get<0>(stalled.first()), true);
            NT_TRY_COMPARE_WITH_TIMEOUT(errors.size(), 1, 2000);
            backend.stop();
        }
    }

    void truncatedSequentialResponseRecoversOrFailsPromptly()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000); // 320,044 bytes (20 s @ 16 KB/s)

        // A. Truncated Content-Length sequential stream recovers via re-resolve and time seek
        // without Range headers and well under the 10 s decoded-progress watchdog.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            std::vector<std::string> requests;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    requests.push_back(req);
                    if (req.find("/trunc-1") != std::string::npos) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                      + wav.substr(0, 48044)); // only 3 s before premature close
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                    }
                    socket->disconnectFromHost();
                });
            });

            TrackedResolver resolver;
            resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/trunc-1");
            resolver.revalidateUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/trunc-2");
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track t;
            t.path = MediaRef{"example.trunc", "recover"}.toUri();
            player.resetQueue({t});

            ElapsedTimer elapsed;
            elapsed.start();
            player.playAt(0);
            NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
            NT_VERIFY2(elapsed.elapsed() < 4000, "Truncated sequential stream waited too long to recover");
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 800, 4000);
            NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
            NT_VERIFY(player.playbackStallReason().empty());
            for (const std::string &r : requests) {
                NT_VERIFY(toLowerAscii(r).find("\nrange:") == std::string::npos);
            }
            player.stop();
        }

        // B. Repeatedly truncated sequential stream fails promptly with a clear error instead
        // of looping or hanging until the 10 s decoded-progress watchdog.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(0, 48044));
                    socket->disconnectFromHost();
                });
            });

            TrackedResolver resolver;
            resolver.requireAdmission = true;
            resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/trunc-fail-1");
            resolver.revalidateUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/trunc-fail-2");
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            nt::SignalSpy reports(player.playbackSessionEvent);
            Track t;
            t.path = MediaRef{"example.trunc", "fail"}.toUri();
            player.resetQueue({t});

            ElapsedTimer elapsed;
            elapsed.start();
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(!player.playbackStallReason().empty(), 4000);
            NT_VERIFY2(elapsed.elapsed() < 4000, "Repeated truncation hung toward the 10 s watchdog");
            NT_COMPARE(resolver.resolutions, 2);
            NT_COMPARE(player.playbackStallReason(), std::string("Stream connection closed unexpectedly"));
            NT_TRY_COMPARE(resolver.activeReads, 0);
            bool sawTruncatedError = false;
            for (const auto &entry : reports) {
                const auto ev = std::get<0>(entry);
                if (ev.kind == PlaybackSessionEvent::Kind::Ended
                    && ev.endReason == PlaybackSessionEvent::EndReason::Error
                    && ev.error == std::string_view("stream_truncated")) {
                    sawTruncatedError = true;
                }
            }
            NT_VERIFY(sawTruncatedError);
        }

        // C. Truncated chunked unknown-length sequential stream (no Content-Length, closed
        // without terminating 0-chunk) also triggers immediate recovery without Range headers.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            std::vector<std::string> requests;
            const auto writeChunk = [](nt::TestSocket *s, const std::string &data) {
                s->write(toHex(data.size()) + "\r\n" + data + "\r\n");
            };
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    requests.push_back(req);
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: none\r\n"
                                  "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
                    if (req.find("/chunk-1") != std::string::npos) {
                        writeChunk(socket, wav.substr(0, 48044));
                        socket->flush();
                        // Deliberately omit terminating "0\r\n\r\n" chunk.
                        socket->disconnectFromHost();
                    } else {
                        writeChunk(socket, wav);
                        socket->write("0\r\n\r\n");
                        socket->disconnectFromHost();
                    }
                });
            });

            TrackedResolver resolver;
            resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/chunk-1");
            resolver.revalidateUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/chunk-2");
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track t;
            t.path = MediaRef{"example.trunc", "chunked"}.toUri();
            player.resetQueue({t});

            ElapsedTimer elapsed;
            elapsed.start();
            player.playAt(0);
            NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
            NT_VERIFY2(elapsed.elapsed() < 4000, "Truncated chunked stream waited too long to recover");
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 800, 4000);
            NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
            for (const std::string &r : requests) {
                NT_VERIFY(toLowerAscii(r).find("\nrange:") == std::string::npos);
            }
            player.stop();
        }
    }

    void sequentialSeekWithinAndBeyondBuffer()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        std::vector<std::string> allRequests;
        int requestsFirst = 0;
        int requestsSecond = 0;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                allRequests.push_back(req);
                if (req.find("/first") != std::string::npos) {
                    ++requestsFirst;
                    // Deliver 3.0 s (48044 bytes) and keep original sequential reader open.
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(0, 48044));
                    socket->flush();
                } else {
                    ++requestsSecond;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                    socket->disconnectFromHost();
                }
            });
        });

        TrackedResolver resolver;
        resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/first");
        resolver.revalidateUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/second");
        resolver.representation.mode = StreamRepresentation::Mode::Sequential;

        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.fetcher", "seq"}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 800, 4000);

        // Seek within the 3.0 s buffer keeps original reader and does NOT re-resolve.
        player.seekTo(200);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200 && backend->position() < 1500, 3000);
        NT_COMPARE(resolver.resolutions, 1);
        NT_COMPARE(requestsFirst, 1);
        NT_COMPARE(requestsSecond, 0);

        // Seek beyond the 3.0 s buffer re-resolves and seeks by time with 0 Range headers.
        player.seekTo(14000);
        NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 14100, 5000);
        NT_COMPARE(requestsSecond, 1);
        NT_VERIFY(std::ranges::contains(resolver.releasedLeases, std::string("lease-1")));
        for (const std::string &req : allRequests) {
            NT_VERIFY(toLowerAscii(req).find("\nrange:") == std::string::npos);
        }
        player.stop();
        NT_TRY_COMPARE(resolver.activeReads, 0);
    }

    void leaseReleaseOnEveryExitPath()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int acceptedSockets = 0;
        int disconnectedSockets = 0;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            ++acceptedSockets;
            socket->onDisconnected([&] { ++disconnectedSockets; });
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n"
                              + wav.substr(0, 48044));
                socket->flush();
            });
        });

        const auto makeTrack = [](const std::string &item) {
            Track t;
            t.path = MediaRef{"example.fetcher", item}.toUri();
            t.title = item;
            return t;
        };

        TrackedResolver resolver;
        resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/stream");

        std::string leaseShutdown;
        std::string leasePreparedAtShutdown;
        {
            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            player.resetQueue({makeTrack("t1"), makeTrack("t2"), makeTrack("t3")});

            // 1. Stop
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);
            const std::string leaseStop = (player.activeSource().lease.leaseId);
            NT_VERIFY(!leaseStop.empty());
            player.stop();
            NT_VERIFY(std::ranges::contains(resolver.releasedLeases, leaseStop));
            NT_TRY_COMPARE(resolver.activeReads, 0);

            // 2. Skip (Next)
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);
            const std::string leaseSkip = (player.activeSource().lease.leaseId);
            player.next();
            NT_VERIFY(std::ranges::contains(resolver.releasedLeases, leaseSkip));
            NT_TRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 1, 4000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);

            // 3. Replace (explicit jump to another track)
            const std::string leaseReplace = (player.activeSource().lease.leaseId);
            player.playAt(2);
            NT_VERIFY(std::ranges::contains(resolver.releasedLeases, leaseReplace));
            NT_TRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 2, 4000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);

            // 4. Disable (extension_disabled invalidation)
            const std::string leaseDisable = (player.activeSource().lease.leaseId);
            NT_VERIFY(resolver.invalidateCb);
            resolver.invalidateCb("example.fetcher", "acct-1", {}, "extension_disabled");
            NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
            NT_VERIFY(!backend->hasSource());
            NT_VERIFY(!player.activeSource().lease.valid());
            NT_TRY_VERIFY(disconnectedSockets == acceptedSockets);
            NT_TRY_COMPARE(resolver.activeReads, 0);
            (void)(leaseDisable);

            // 5. Shutdown (PlayerCore + backend destruction while stream is active)
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 150, 4000);
            leaseShutdown = (player.activeSource().lease.leaseId);
            leasePreparedAtShutdown = resolver.issuedLeases.back();
            NT_VERIFY(!leaseShutdown.empty());
            NT_VERIFY(!std::ranges::contains(resolver.releasedLeases, leaseShutdown));
        }

        // After PlayerCore scope exit (shutdown), active & prepared leases and read reservation must be released.
        NT_VERIFY(std::ranges::contains(resolver.releasedLeases, leaseShutdown));
        NT_VERIFY(std::ranges::contains(resolver.releasedLeases, leasePreparedAtShutdown));
        NT_COMPARE(resolver.activeReads, 0);
        NT_TRY_VERIFY(disconnectedSockets >= 5);
    }

    void noUrlOrTokenInLogsOrErrors()
    {
        static std::mutex logMutex;
        static std::vector<std::string> capturedLogs;
        {
            std::lock_guard lock(logMutex);
            capturedLogs.clear();
        }
        const auto prevSink = muzaiten::native::setLogSink([](muzaiten::native::LogLevel, std::string_view, std::string_view msg) {
            std::lock_guard lock(logMutex);
            capturedLogs.emplace_back(msg);
        });
        const auto restoreHandler = nt::makeScopeGuard([prevSink] { muzaiten::native::setLogSink(prevSink); });

        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = nt::makeScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        const std::string wav = makeToneWavBytes(440.0, 500);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                if (req.find("/ok") != std::string::npos) {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                } else if (req.find("/redir") != std::string::npos) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:9/evil?secret=REDIRECT_SECRET_111\r\n"
                                  "Content-Length: 0\r\nConnection: close\r\n\r\n");
                } else if (req.find("/hls") != std::string::npos) {
                    const std::string body("#EXTM3U\n#EXT-X-VERSION:3\n");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/vnd.apple.mpegurl\r\nContent-Length: "
                                  + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                } else {
                    socket->write("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                }
                socket->disconnectFromHost();
            });
        });

        const std::string secretToken = "SUPER_SECRET_STREAM_TOKEN_987654";
        const std::string endpointToken = "127.0.0.1:" + std::to_string(server.serverPort());
        std::vector<std::string> observedErrors;
        std::vector<std::string> observedTech;

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.errorOccurred.connect([&](const std::string &msg, PlaybackBackend::OutputFailure) {
            observedErrors.push_back((msg));
        });
        backend.technicalInfoChanged.connect([&](const std::string &msg) {
            observedTech.push_back((msg));
        });

        std::vector<std::uint64_t> attempts;
        for (const std::string &path : {std::string("/ok"), std::string("/redir"),
                                    std::string("/hls"), std::string("/err500")}) {
            const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + path + "?token=" + secretToken;
            const auto attempt = PlaybackTiming::request();
            attempts.push_back(attempt);
            backend.setTimingAttempt(attempt);
            backend.setSourceIdentity(MediaRef{"example.secret", path}.toUri(), url);
            nt::SignalSpy finished(backend.finished);
            const int errBefore = observedErrors.size();
            backend.play(url);
            if (path == std::string_view("/ok")) {
                NT_TRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 4000);
            } else {
                NT_TRY_VERIFY_WITH_TIMEOUT(observedErrors.size() > errBefore, 4000);
            }
            backend.stop();
        }

        NT_COMPARE(observedErrors.size(), 3);
        const auto checkClean = [&](const std::string &surface, const std::string &text) {
            NT_VERIFY2(text.find(secretToken) == std::string::npos, (surface + ": leaked secret token").c_str());
            NT_VERIFY2(text.find(endpointToken) == std::string::npos, (surface + ": leaked URL endpoint").c_str());
            NT_VERIFY2(text.find("REDIRECT_SECRET_111") == std::string::npos, (surface + ": leaked redirect URL").c_str());
            NT_VERIFY2(text.find("http://") == std::string::npos, (surface + ": leaked raw http:// URL").c_str());
        };
        for (const std::string &err : observedErrors) checkClean(std::string("errorOccurred"), err);
        for (const std::string &info : observedTech) checkClean(std::string("technicalInfo"), info);
        {
            std::lock_guard lock(logMutex);
            for (const std::string &line : capturedLogs) checkClean(std::string("native log"), line);
        }
        for (const std::uint64_t attempt : attempts) {
            const std::string json = muzaiten::native::dumpJson(
                TimingHistory::instance().playback(
                    PlaybackTiming::attemptToken(attempt), false));
            checkClean(std::string("TimingHistory"), json);
        }
    }

    void loopbackProxyBypassAndAdaptiveRefusal()
    {
        const std::string wav = makeToneWavBytes(440.0, 500);
        OwnedTcpServer origin, decoyProxy, redirectTarget;
        NT_VERIFY(origin.listen());
        NT_VERIFY(decoyProxy.listen());
        NT_VERIFY(redirectTarget.listen());

        origin.onNewConnection([&] {
            auto *socket = origin.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                if (req.find("/sniff-hls") != std::string::npos) {
                    const std::string body("#EXTM3U\n#EXT-X-TARGETDURATION:10\n");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                  + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                } else if (req.find("/dash") != std::string::npos) {
                    const std::string body("<MPD xmlns=\"urn:mpeg:dash:schema:mpd:2011\"></MPD>");
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/dash+xml\r\nContent-Length: "
                                  + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                } else if (req.find("/redir") != std::string::npos) {
                    socket->write("HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:"
                                  + std::to_string(redirectTarget.serverPort())
                                  + "/other.wav\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                } else {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                }
                socket->disconnectFromHost();
            });
        });

        const nt::ScopedEnv envProxy("http_proxy", "http://127.0.0.1:" + std::to_string(decoyProxy.serverPort()));

        int proxyHits = 0;
        int redirectHits = 0;
        decoyProxy.onNewConnection([&] { ++proxyHits; });
        redirectTarget.onNewConnection([&] { ++redirectHits; });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });

        // Loopback localhost URL bypasses proxy and succeeds.
        {
            const std::string url = "http://localhost:" + std::to_string(origin.serverPort()) + "/good";
            backend.setSourceIdentity(MediaRef{"example.proxy", "good"}.toUri(), url);
            nt::SignalSpy finished(backend.finished);
            backend.play(url);
            NT_TRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 4000);
        }

        // Redirect, DASH MIME, and sniffed #EXTM3U are all refused.
        for (const std::string &path : {std::string("/redir"), std::string("/dash"), std::string("/sniff-hls")}) {
            const std::string url = "http://127.0.0.1:" + std::to_string(origin.serverPort()) + path;
            backend.setSourceIdentity(MediaRef{"example.proxy", path}.toUri(), url);
            nt::SignalSpy errors(backend.errorOccurred);
            backend.play(url);
            NT_TRY_VERIFY_WITH_TIMEOUT(!errors.empty(), 4000);
            backend.stop();
        }

        NT_COMPARE(proxyHits, 0);
        NT_COMPARE(redirectHits, 0);
    }

    void profileSettingAndEnvSwitch()
    {
        PlaybackProfile p;
        NT_COMPARE(p.streamFetcher, std::string("auto"));
        NT_COMPARE(p.streamBufferMb, kDefaultStreamBufferMb);
        NT_COMPARE(p.openingCacheMb, 32);
        NT_COMPARE(kDefaultStreamBufferMb, 16);

        p.streamFetcher = "host";
        p.streamBufferMb = 24;
        p.openingCacheMb = 48;
        const PlaybackProfile roundTripped = playbackProfileFromJson(playbackProfileToJson(p));
        NT_COMPARE(roundTripped.streamFetcher, std::string("host"));
        NT_COMPARE(roundTripped.streamBufferMb, 24);
        NT_COMPARE(roundTripped.openingCacheMb, 48);

        const PlaybackProfile clamped = playbackProfileFromJson(
            R"({"streamFetcher":"invalid","streamBufferMb":9999,"openingCacheMb":9999})");
        NT_COMPARE(clamped.streamFetcher, std::string("auto"));
        NT_COMPARE(clamped.streamBufferMb, 256);
        NT_COMPARE(clamped.openingCacheMb, 256);

        auto envFetcher = nt::ScopedEnv::unset("MUZAITEN_STREAM_FETCHER");
        auto envBuf = nt::ScopedEnv::unset("MUZAITEN_STREAM_BUFFER_MB");

        NT_COMPARE(defaultStreamFetcherMode(), StreamFetcherMode::Host);
        NT_COMPARE(resolveStreamFetcherMode("host"), StreamFetcherMode::Host);
        NT_COMPARE(resolveStreamFetcherMode("gstreamer"), StreamFetcherMode::GStreamer);
        NT_COMPARE(resolveStreamFetcherMode("auto"), defaultStreamFetcherMode());

        ::setenv("MUZAITEN_STREAM_FETCHER", "host", 1);
        NT_COMPARE(resolveStreamFetcherMode("gstreamer"), StreamFetcherMode::Host);
        ::setenv("MUZAITEN_STREAM_FETCHER", "gstreamer", 1);
        NT_COMPARE(resolveStreamFetcherMode("host"), StreamFetcherMode::GStreamer);

        NT_COMPARE(resolveStreamBufferBytes(16), std::int64_t(16) * 1024 * 1024);
        ::setenv("MUZAITEN_STREAM_BUFFER_MB", "8", 1);
        NT_COMPARE(resolveStreamBufferBytes(16), std::int64_t(8) * 1024 * 1024);
    }

    void sequentialWebmCuesEndOversizedAndUnindexedSeeks()
    {
        const std::string cuesEnd = makeWebmOpusBytes(60, /*withCues=*/true);
        const std::string noCues = makeWebmOpusBytes(60, /*withCues=*/false);
        NT_VERIFY2(cuesEnd.size() > 300 * 1024, "Expected synthetic cues-end WebM/Opus bytes");
        NT_VERIFY2(noCues.size() > 300 * 1024, "Expected synthetic unindexed WebM/Opus bytes");

        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        std::vector<std::string> allRequests;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                allRequests.push_back(req);
                if (req.find("/fail-500") != std::string::npos) {
                    socket->write("HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
                    socket->disconnectFromHost();
                    return;
                }
                const std::string &body = req.find("/no-cues") != std::string::npos ? noCues : cuesEnd;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/webm\r\nAccept-Ranges: bytes\r\nContent-Length: "
                              + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
                socket->disconnectFromHost();
            });
        });

        // A. Sequential cues-end larger than buffer capacity recovers via audio-pad skip with 0 Range headers.
        {
            allRequests.clear();
            TrackedResolver resolver;
            resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/cues-end");
            resolver.revalidateUrl = resolver.currentUrl;
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            backend->setStreamBufferCapacityOverride(256 * 1024);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{"example.fetcher", "oversized-cues"}.toUri();
            track.durationMs = 60000;
            player.resetQueue({track});
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);

            player.seekTo(25000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 25200 && backend->position() < 35000,
                                     10000);
            NT_VERIFY(player.playbackErrorCode().empty());
            for (const std::string &req : allRequests) {
                NT_VERIFY2(toLowerAscii(req).find("\nrange:") == std::string::npos, "Sequential oversized seek must not send Range");
            }
            player.stop();
        }

        // B. Sequential unindexed (no-cues) forward and backward seeks under both Host and GStreamer fetchers.
        for (const StreamFetcherMode mode : {StreamFetcherMode::Host, StreamFetcherMode::GStreamer}) {
            allRequests.clear();
            TrackedResolver resolver;
            resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/no-cues");
            resolver.revalidateUrl = resolver.currentUrl;
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(mode);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{"example.fetcher", "unindexed-webm"}.toUri();
            track.durationMs = 60000;
            player.resetQueue({track});
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);

            player.seekTo(20000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 20200 && backend->position() < 28000,
                                     8000);
            player.seekTo(8000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 8200 && backend->position() < 15000,
                                     8000);
            NT_VERIFY(player.playbackErrorCode().empty());
            if (mode == StreamFetcherMode::Host) {
                for (const std::string &req : allRequests) {
                    NT_VERIFY2(toLowerAscii(req).find("\nrange:") == std::string::npos, "Host sequential unindexed seek must not send Range");
                }
            }
            player.stop();
        }

        // C. Forced HTTP 500 records fixed reason code source_open_failed in backend, PlayerCore, and TimingHistory.
        {
            const bool prevCollecting = PlaybackTiming::collecting;
            PlaybackTiming::collecting = true;
            const auto restoreTiming = nt::makeScopeGuard([prevCollecting] { PlaybackTiming::collecting = prevCollecting; });

            TrackedResolver resolver;
            resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/fail-500");
            resolver.representation.mode = StreamRepresentation::Mode::Sequential;

            auto *backend = new GStreamerPlaybackBackend;
            backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{"example.fetcher", "fail-500"}.toUri();
            player.resetQueue({track});
            const std::uint64_t attempt = PlaybackTiming::request();
            player.playAt(0, true, false, false, true, ResolvePurpose::Play, attempt);

            NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Error, 5000);
            NT_COMPARE(backend->lastErrorCode(), std::string("source_open_failed"));
            NT_COMPARE(player.playbackErrorCode(), std::string("source_open_failed"));
            NT_VERIFY(!player.playbackErrorMessage().empty());

            const muzaiten::native::Json timing = TimingHistory::instance().playback(
                PlaybackTiming::attemptToken(attempt), false);
            bool sawReason = false;
            for (const auto &playVal : muzaiten::native::getArrayOrEmpty(timing, "plays")) {
                for (const auto &row : muzaiten::native::getArrayOrEmpty(playVal, "rows")) {
                    if (!muzaiten::native::getBool(row, "ok", true)
                        && muzaiten::native::getString(row, "reason") == "source_open_failed") {
                        sawReason = true;
                    }
                }
            }
            NT_VERIFY2(sawReason, "Expected TimingHistory failed row with reason=source_open_failed");
            player.stop();
            NT_VERIFY(player.playbackErrorCode().empty());
        }
    }

    void rangedFragmentedDashSeeksAfterOpeningEviction()
    {
        const std::string dash = makeDashMp4Bytes(60);
        NT_VERIFY2(dash.size() > 1024 * 1024, "Expected fragmented DASH MP4 larger than small test buffer");

        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int rangeRequests = 0;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                const auto range = parseRangeHeader(req);
                if (range) {
                    ++rangeRequests;
                    const std::int64_t start = range->first;
                    const std::int64_t end = !range->last
                        ? static_cast<std::int64_t>(dash.size()) - 1
                        : std::min<std::int64_t>(*range->last, static_cast<std::int64_t>(dash.size()) - 1);
                    const std::string slice = dash.substr(start, end - start + 1);
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/mp4\r\n"
                                  "ETag: \"dash-v1\"\r\nAccept-Ranges: bytes\r\nContent-Range: bytes "
                                  + std::to_string(start) + "-" + std::to_string(end) + "/"
                                  + std::to_string(dash.size()) + "\r\nContent-Length: "
                                  + std::to_string(slice.size()) + "\r\nConnection: close\r\n\r\n" + slice);
                } else {
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/mp4\r\n"
                                  "ETag: \"dash-v1\"\r\nAccept-Ranges: bytes\r\nContent-Length: "
                                  + std::to_string(dash.size()) + "\r\nConnection: close\r\n\r\n" + dash);
                }
                socket->disconnectFromHost();
            });
        });

        TrackedResolver resolver;
        resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/dash.m4a");
        resolver.representation.mode = StreamRepresentation::Mode::Ranged;
        resolver.representation.contentLength = dash.size();
        resolver.representation.etag = "\"dash-v1\"";
        resolver.durationMs = 60000;

        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend->setStreamBufferCapacityOverride(256 * 1024);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.fetcher", "dash-evict"}.toUri();
        track.durationMs = 60000;
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);

        player.seekTo(15000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 15200 && backend->position() < 23000,
                                 8000);
        // Advance far enough to push the 256 KiB sliding buffer past byte 0.
        player.seekTo(45000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 45200 && backend->position() < 53000,
                                 8000);
        // Backward seek after opening eviction must rewind via opening cache / Range without re-resolving.
        player.seekTo(20000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 20200 && backend->position() < 28000,
                                 8000);
        NT_COMPARE(resolver.resolutions, 1);
        NT_VERIFY(rangeRequests >= 1);
        NT_VERIFY(player.playbackErrorCode().empty());
        player.stop();
    }

    void adoptedPreparedSessionRebindsRuntimeHooks()
    {
        const std::string wav = makeToneWavBytes(440.0, 20000);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;
        nt::TestSocket *firstSocket = nullptr;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const std::string req = socket->readAll();
                ++requests;
                const auto range = parseRangeHeader(req);
                if (!range) {
                    firstSocket = socket;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\n"
                                  "Accept-Ranges: bytes\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                                  + wav.substr(0, 12 * 16000 + 44));
                    socket->flush();
                    return;
                }
                const std::int64_t start = range->first;
                const std::string tail = wav.substr(start);
                socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\nETag: \"v2-mismatch\"\r\n"
                              "Accept-Ranges: bytes\r\nContent-Range: bytes "
                              + std::to_string(start) + "-" + std::to_string(wav.size() - 1) + "/"
                              + std::to_string(wav.size()) + "\r\nContent-Length: "
                              + std::to_string(tail.size()) + "\r\nConnection: close\r\n\r\n" + tail);
                socket->disconnectFromHost();
            });
        });

        const bool prevCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreTiming = nt::makeScopeGuard([prevCollecting] { PlaybackTiming::collecting = prevCollecting; });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/adopt";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.openingKey = "adopt-rebind";
        info.extensionId = "example.fetcher";
        info.connectionId = "acct-1";
        info.bitrateKbps = 128;
        info.durationMs = 20000;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = wav.size();
        info.representation.etag = "\"v1\"";

        backend.prepareServiceOpening(url, info, false);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.preparedServiceOpeningUsable(url), 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.serviceOpeningCacheBytes() > 100000, 3000);
        NT_VERIFY(firstSocket != nullptr);

        const std::uint64_t attempt = PlaybackTiming::request();
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{"example.fetcher", "adopt"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 100, 3000);
        NT_VERIFY(hasTimingStage(attempt, "prepared-hit", true));
        NT_COMPARE(requests, 1);

        // Dropping the upstream socket after adoption forces a Range continuation whose validator mismatches.
        // Without rebindRuntimeHooks(), continuationRejected would remain unbound and never surface an error.
        firstSocket->disconnectFromHost();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 5000);
        NT_COMPARE(backend.lastErrorCode(), std::string("continuation_rejected"));
        backend.stop();
    }

    void seekPastEndFinishesCleanlyAndClampsWhenPaused()
    {
        const std::string webm = makeWebmOpusBytes(30, /*withCues=*/false);
        NT_VERIFY(!webm.empty());
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        int requests = 0;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/webm\r\nAccept-Ranges: bytes\r\nContent-Length: "
                              + std::to_string(webm.size()) + "\r\nConnection: close\r\n\r\n" + webm);
                socket->disconnectFromHost();
            });
        });

        TrackedResolver resolver;
        resolver.currentUrl = std::string("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/past-end");
        resolver.representation.mode = StreamRepresentation::Mode::Sequential;
        resolver.durationMs = 30000;

        auto *backend = new GStreamerPlaybackBackend;
        backend->setStreamFetcherModeOverride(StreamFetcherMode::Host);
        PlayerCore player(backend);
        player.setMediaResolver(&resolver);

        Track t1;
        t1.path = MediaRef{"example.fetcher", "past-end-1"}.toUri();
        t1.durationMs = 30000;
        Track t2;
        t2.path = MediaRef{"example.fetcher", "past-end-2"}.toUri();
        t2.durationMs = 30000;

        // 1. Playing single track: seek past end stops cleanly with no error and no extra fetch.
        player.resetQueue({t1});
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);
        const int reqBefore = requests;
        player.seekTo(30000000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 4000);
        NT_VERIFY(player.playbackErrorCode().empty());
        NT_COMPARE(requests, reqBefore);

        // 2. Playing 2-track queue: seek past end advances cleanly to track 2.
        player.resetQueue({t1, t2});
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() >= 250, 5000);
        player.seekTo(30000000);
        NT_TRY_VERIFY_WITH_TIMEOUT(player.queueIndex() == 1
                                     && backend->state() == PlaybackBackend::State::Playing
                                     && backend->position() >= 150,
                                 5000);
        NT_VERIFY(player.playbackErrorCode().empty());

        // 3. Paused track: seek past end clamps near duration without error.
        player.pause();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Paused, 3000);
        player.seekTo(30000000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Paused
                                     && backend->position() >= 28000 && backend->position() <= 30000,
                                 5000);
        NT_VERIFY(player.playbackErrorCode().empty());
        player.stop();
    }

    void unrecoverableServiceSeekEmitsExplicitErrorCode()
    {
        const std::string webm = makeWebmOpusBytes(60, /*withCues=*/false);
        NT_VERIFY(webm.size() > 300 * 1024);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/webm\r\nAccept-Ranges: bytes\r\nContent-Length: "
                              + std::to_string(webm.size()) + "\r\nConnection: close\r\n\r\n" + webm);
                socket->disconnectFromHost();
            });
        });

        // No serviceReResolve callback wired: once the 256 KiB sequential buffer evicts byte 0,
        // backward seek cannot rewind or re-resolve and must surface explicit seek_failed instead of ignoring.
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setStreamBufferCapacityOverride(256 * 1024);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/no-reresolve";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.extensionId = "example.fetcher";
        info.durationMs = 60000;
        info.representation.mode = StreamRepresentation::Mode::Sequential;
        backend.setSourceIdentity(MediaRef{"example.fetcher", "no-reresolve"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 250, 5000);

        backend.seek(45000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() >= 45200 && backend.position() < 54000,
                                 8000);

        backend.seek(10000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 5000);
        NT_COMPARE(backend.lastErrorCode(), std::string("seek_failed"));
        backend.stop();
    }

    void backwardSeekDuringReadAndSmallBufferForwardSkipNeverDropBytes()
    {
        // Build deterministic 320 KiB payload where every 4-byte word encodes its index.
        constexpr std::int64_t kTotalBytes = 320 * 1024;
        std::string payload(static_cast<std::size_t>(kTotalBytes), '\0');
        for (std::int64_t i = 0; i < kTotalBytes / 4; ++i) {
            const std::uint32_t v = static_cast<std::uint32_t>(i);
            std::memcpy(payload.data() + i * 4, &v, 4);
        }

        // 1. Concurrent backward in-buffer seeks while chunks trickle into a small buffer
        //    must retain spillover bytes and deliver an exact byte-for-byte stream.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            nt::TestSocket *activeSocket = nullptr;
            std::int64_t sent = 0;
            muzaiten::native::EventLoop::TimerId trickleId = 0;
            const auto stopTrickle = nt::makeScopeGuard([&] {
                if (trickleId != 0) muzaiten::native::EventLoop::requireCurrent().cancelTimer(trickleId);
            });
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                activeSocket = socket;
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                  + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n");
                    // Send initial 48 KiB immediately, then trickle 16 KiB per tick.
                    const std::int64_t first = 48 * 1024;
                    socket->write(std::string_view(payload.data(), static_cast<std::size_t>(first)));
                    sent = first;
                    trickleId = muzaiten::native::EventLoop::requireCurrent().scheduleEvery(
                        std::chrono::milliseconds(2), [&] {
                            if (!activeSocket || static_cast<std::size_t>(sent) >= payload.size()) {
                                muzaiten::native::EventLoop::requireCurrent().cancelTimer(trickleId);
                                trickleId = 0;
                                if (activeSocket) activeSocket->disconnectFromHost();
                                return;
                            }
                            const std::int64_t chunk = std::min<std::int64_t>(16 * 1024, static_cast<std::int64_t>(payload.size()) - sent);
                            activeSocket->write(std::string_view(payload.data() + sent, static_cast<std::size_t>(chunk)));
                            sent += chunk;
                        });
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/spillover";
            req.deliveryKind = "loopback-gateway";
            req.representation.mode = StreamRepresentation::Mode::Sequential;
            req.bufferCapacityBytes = 64 * 1024;
            req.bitrateKbps = 512;

            auto session = fetcher.open(std::move(req));
            NT_TRY_VERIFY_WITH_TIMEOUT(session->stats().windowEnd >= 48 * 1024, 3000);

            // Read forward near the end of the 64 KiB buffer, then seek back to 0 repeatedly
            // while network chunks are arriving, triggering the TOCTOU spillover path.
            std::string collected;
            collected.reserve(static_cast<std::size_t>(kTotalBytes));
            int backwardSeeks = 0;
            ElapsedTimer guard;
            guard.start();
            while (collected.size() < payload.size() && guard.elapsed() < 8000) {
                if (backwardSeeks < 4) {
                    const auto st = session->stats();
                    if (st.readOffset >= 32 * 1024 && st.windowStart == 0 && !st.eof) {
                        NT_VERIFY(session->requestSeek(0));
                        collected.clear();
                        ++backwardSeeks;
                    }
                }
                std::int64_t offset = -1;
                const std::string sliceStr = session->readBytes(4096, &offset);
                const std::string &slice = sliceStr;
                if (!slice.empty()) {
                    NT_COMPARE(offset, static_cast<std::int64_t>(collected.size()));
                    const std::string expected = payload.substr(static_cast<std::size_t>(offset), slice.size());
                    NT_COMPARE(slice, expected);
                    collected.append(slice);
                } else {
                    NT_WAIT(5);
                }
            }
            NT_COMPARE(collected.size(), payload.size());
            NT_COMPARE(collected, payload);
            session->cancel();
        }

        // 2. Forward-skip with a 16 KiB buffer (smaller than 64 KiB reply read chunk)
        //    must land cleanly at the exact target offset without dropping trailing bytes.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: "
                                  + std::to_string(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
                    socket->disconnectFromHost();
                });
            });

            HostStreamFetcher fetcher;
            NetworkStreamRequest req;
            req.url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/small-skip";
            req.deliveryKind = "loopback-gateway";
            req.representation.mode = StreamRepresentation::Mode::Sequential;
            req.bufferCapacityBytes = 16 * 1024;
            req.allowSequentialForwardSkip = true;

            auto session = fetcher.open(std::move(req));
            NT_TRY_VERIFY_WITH_TIMEOUT(session->stats().windowEnd >= 16 * 1024, 3000);

            constexpr std::int64_t kSkipTarget = 100 * 1024;
            NT_VERIFY(session->requestSeek(kSkipTarget));

            std::string tail;
            tail.reserve(static_cast<std::size_t>(kTotalBytes - kSkipTarget));
            ElapsedTimer guard;
            guard.start();
            while (tail.size() < (kTotalBytes - kSkipTarget) && guard.elapsed() < 8000) {
                std::int64_t offset = -1;
                const std::string sliceStr = session->readBytes(4096, &offset);
                const std::string &slice = sliceStr;
                if (!slice.empty()) {
                    NT_COMPARE(offset, kSkipTarget + static_cast<std::int64_t>(tail.size()));
                    const std::string expected = payload.substr(static_cast<std::size_t>(offset), slice.size());
                    NT_COMPARE(slice, expected);
                    tail.append(slice);
                } else {
                    NT_WAIT(5);
                }
            }
            NT_COMPARE(tail.size(), static_cast<std::size_t>(kTotalBytes - kSkipTarget));
            NT_COMPARE(tail, payload.substr(static_cast<std::size_t>(kSkipTarget)));
            session->cancel();
        }
    }

    void purgeServiceOpeningsRevokesActiveRangeContinuation()
    {
        const std::string wav = makeToneWavBytes(440.0, 4000, 44100);
        NT_VERIFY(wav.size() > 160 * 1024);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        nt::TestSocket * firstSocket;
        int requests = 0;

        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                ++requests;
                if (requests == 1) {
                    firstSocket = socket;
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                                  "ETag: \"rev-1\"\r\nContent-Length: "
                                  + std::to_string(wav.size()) + "\r\nConnection: keep-alive\r\n\r\n"
                                  + wav.substr(0, 128 * 1024));
                } else {
                    socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                  "ETag: \"rev-1\"\r\nContent-Range: bytes "
                                  + std::to_string(128 * 1024) + "-" + std::to_string(wav.size() - 1)
                                  + "/" + std::to_string(wav.size()) + "\r\nContent-Length: "
                                  + std::to_string(wav.size() - 128 * 1024) + "\r\nConnection: close\r\n\r\n"
                                  + wav.substr(128 * 1024));
                    socket->disconnectFromHost();
                }
            });
        });

        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/revoke-cont";

        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.extensionId = "example.fetcher";
        info.connectionId = "conn-1";
        info.leaseId = "lease-1";
        info.openingKey = "example.fetcher:revoke-cont";
        info.durationMs = 4000;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = wav.size();
        info.representation.etag = "\"rev-1\"";
        backend.setSourceIdentity(MediaRef{"example.fetcher", "revoke-cont"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);

        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 100, 3000);
        NT_VERIFY(firstSocket != nullptr);
        NT_COMPARE(requests, 1);

        // Revoking the active lease prevents any further HTTP Range continuation after disconnect.
        backend.purgeServiceOpenings("example.fetcher", "conn-1", "lease-1");
        firstSocket->disconnectFromHost();

        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 5000);
        NT_COMPARE(backend.lastErrorCode(), std::string("continuation_rejected"));
        NT_COMPARE(requests, 1);
        backend.stop();
    }
};

NT_MAIN(HostStreamFetcherTest)
