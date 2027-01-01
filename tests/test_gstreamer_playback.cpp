#include <any>
#include <sstream>
#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private
#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "core/TimingHistory.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"
#include "playback/GStreamerInit.h"
#include "playback/OutputEndpointMonitor.h"
#include "playback/PipeWireStreamWatch.h"
#include "playback/PlaybackProfileJson.h"
#include "player/PlayerCore.h"

#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <gst/audio/audio.h>
#include <gst/gst.h>
#include <sys/resource.h>

#include <format>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

static std::string fileUrlStd(const std::string &path)
{
    return muzaiten::native::fileUrlFromLocalPath(path);
}

namespace {

bool hasOkStage(std::uint64_t attempt, std::string_view stage)
{
    const auto plays = muzaiten::native::getArrayOrEmpty(TimingHistory::instance().playback(
        PlaybackTiming::attemptToken(attempt), false), "plays");
    if (plays.empty()) return false;
    for (const auto &row : muzaiten::native::getArrayOrEmpty(plays.front(), "rows")) {
        if (muzaiten::native::getString(row, "stage") == stage
            && muzaiten::native::getBool(row, "ok")) {
            return true;
        }
    }
    return false;
}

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

bool writeToneWav(const std::string &path, double frequencyHz, int durationMs)
{
    constexpr std::uint32_t sampleRate = 8000;
    constexpr std::uint16_t channels = 1;
    constexpr std::uint16_t bitsPerSample = 16;
    const std::uint32_t sampleCount = sampleRate * static_cast<std::uint32_t>(durationMs) / 1000;
    const std::uint32_t dataBytes = sampleCount * channels * (bitsPerSample / 8);

    std::string buf;
    buf.reserve(44 + dataBytes);
    auto put16 = [&](std::uint16_t v) {
        buf.push_back(static_cast<char>(v & 0xFFu));
        buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
    };
    auto put32 = [&](std::uint32_t v) {
        buf.push_back(static_cast<char>(v & 0xFFu));
        buf.push_back(static_cast<char>((v >> 8) & 0xFFu));
        buf.push_back(static_cast<char>((v >> 16) & 0xFFu));
        buf.push_back(static_cast<char>((v >> 24) & 0xFFu));
    };
    buf.append("RIFF", 4);
    put32(36 + dataBytes);
    buf.append("WAVEfmt ", 8);
    put32(16);
    put16(1);
    put16(channels);
    put32(sampleRate);
    put32(sampleRate * channels * (bitsPerSample / 8));
    put16(static_cast<std::uint16_t>(channels * (bitsPerSample / 8)));
    put16(bitsPerSample);
    buf.append("data", 4);
    put32(dataBytes);

    constexpr double tau = 6.2831853071795864769;
    for (std::uint32_t sample = 0; sample < sampleCount; ++sample) {
        const double phase = tau * frequencyHz * static_cast<double>(sample)
            / static_cast<double>(sampleRate);
        const auto s16 = static_cast<std::int16_t>(std::sin(phase) * 12000.0);
        put16(static_cast<std::uint16_t>(s16));
    }
    return nt::writeFile(path, buf);
}

// Stereo DSD64 in the DSF container, filled with the DSD idle pattern.
bool writeSilentDsf(const std::string &path, int seconds)
{
    constexpr std::uint64_t rate = 2822400;
    constexpr std::uint64_t block = 4096;
    constexpr std::uint64_t channels = 2;
    const std::uint64_t samples = rate * static_cast<std::uint64_t>(seconds);
    const std::uint64_t audio = (samples / 8 + block - 1) / block * block * channels;
    std::string dsf;
    const auto put = [&dsf](std::uint64_t value, int width) {
        for (int i = 0; i < width; ++i) dsf.push_back(static_cast<char>((value >> (8 * i)) & 0xFFu));
    };
    dsf += "DSD ";
    put(28, 8);
    put(28 + 52 + 12 + audio, 8);
    put(0, 8);
    dsf += "fmt ";
    put(52, 8);
    for (const std::uint64_t field : {std::uint64_t{1}, std::uint64_t{0}, std::uint64_t{2}, channels, rate,
                                      std::uint64_t{1}}) put(field, 4);
    put(samples, 8);
    put(block, 4);
    put(0, 4);
    dsf += "data";
    put(12 + audio, 8);
    dsf.append(audio, '\x69');
    return nt::writeFile(path, dsf);
}

// The initial response delivers 1.5 seconds of PCM. A flushing seek must
// request a new byte range before it can preroll at the requested position.
class RangeAudioServer final {
public:
    RangeAudioServer(std::string wav, int seekDelayMs)
        : m_wav(std::move(wav)), m_seekDelayMs(seekDelayMs)
    {
        m_server.onNewConnection([this] {
            auto *socket = m_server.nextPendingConnection();
            socket->onReadyRead([this, socket, tok = m_server.aliveToken()] {
                if (socket->peek(socket->bytesAvailable()).find("\r\n\r\n") == std::string::npos) return;
                const auto request = socket->readAll();
                const auto range = parseRangeHeader(request);
                const std::int64_t first = range ? range->first : 0;
                const std::int64_t last = (range && range->last)
                    ? *range->last : static_cast<std::int64_t>(m_wav.size()) - 1;
                offsets.push_back(first);
                std::string headers = "HTTP/1.1 ";
                if (range) {
                    headers += "206 Partial Content\r\nContent-Range: bytes " + std::to_string(first)
                        + "-" + std::to_string(last) + "/" + std::to_string(m_wav.size());
                } else {
                    headers += "200 OK";
                }
                socket->write(headers + "\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                              "ETag: \"range-v1\"\r\nContent-Length: "
                              + std::to_string(last - first + 1) + "\r\nConnection: close\r\n\r\n");
                if (offsets.size() == 1) {
                    socket->write(m_wav.substr(0, 24044));
                } else if (m_seekDelayMs >= 0) {
                    muzaiten::native::EventLoop::requireCurrent().scheduleAfter(
                        std::chrono::milliseconds(m_seekDelayMs),
                        [this, socket, tok, first, last] {
                            if (!tok.alive()) return;
                            socket->write(m_wav.substr(static_cast<std::size_t>(first),
                                                       static_cast<std::size_t>(last - first + 1)));
                            socket->disconnectFromHost();
                        });
                }
            });
        });
    }

    bool listen(std::uint16_t port = 0) { return m_server.listen(port); }
    std::uint16_t serverPort() const { return m_server.serverPort(); }

    std::vector<std::int64_t> offsets;

private:
    OwnedTcpServer m_server;
    const std::string m_wav;
    const int m_seekDelayMs;
};

class DelayedServiceResolver final : public MediaResolver {
public:
    std::string original, replacement;
    bool grantLease = false;
    std::string connectionId;
    StreamRepresentation representation;
    std::int64_t now = 1000;
    int resolutions = 0;
    std::vector<PlaybackSessionEvent> admissions;
    std::function<void()> replace;
    LeaseInvalidated invalidate;
    void setLeaseInvalidatedCallback(LeaseInvalidated callback) override { invalidate = std::move(callback); }

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        const auto id = static_cast<Async::RequestId>(++resolutions);
        PlayableSource source;
        source.url = purpose == ResolvePurpose::Revalidate ? replacement : original;
        source.extensionId = "example.native";
        source.connectionId = connectionId;
        source.expiresAtMs = now + 60000;
        source.representation = representation;
        if (grantLease) {
            source.lease = {source.extensionId, std::to_string(id), track.queueOccurrenceId,
                connectionId, 0, 1, source.expiresAtMs};
        }
        auto resolved = [id, source, done = std::move(done)] {
            done({id, 0, Async::Status::Ok, source, {}});
        };
        if (purpose == ResolvePurpose::Revalidate) replace = std::move(resolved);
        else resolved();
        return id;
    }
    void cancel(Async::RequestId) override { replace = {}; }
    bool requiresPlaybackAdmission(const Track &) const override { return true; }
    void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
    {
        admissions.push_back(event);
        done(true, {});
    }
};

} // namespace

class GStreamerPlaybackTest final {
public:
    NT_SUITE(GStreamerPlaybackTest)
        NT_DATA_CASE(duplicateSourceFailureReportsOnce)
        NT_DATA_CASE(refusalBeforeTheSourceExistsIsReported)
        NT_CASE(toggleDuringStartupSeekKeepsPause)
        NT_CASE(networkContinuationDripAndHold)
        NT_CASE(stalledHttpOpenPausesUntilExplicitPlay)
        NT_CASE(openDeadlineChecksPipelineWhenBusNotificationsAreMissing)
        NT_DATA_CASE(repeatedServiceTransportRequest)
        NT_DATA_CASE(bufferingAfterServiceSeek)
        NT_CASE(terminalStallObserverCanPlayAnotherOccurrence)
        NT_DATA_CASE(streamErrorWhileReplacementIsPending)
        NT_DATA_CASE(releasingPauseRestoresPositionOnTheCorrectSinkState)
        NT_CASE(releasedPauseStopsPolling)
        NT_DATA_CASE(nativeRestoreKeepsTheLatestPauseAndSeekIntent)
        NT_CASE(nativeRestoreCanReloadPausedAndCancelForAnotherTrack)
        NT_CASE(nativeRestoreResumesBeforeTheFirstPlayingMessageIsDrained)
        NT_CASE(nativeRestoreTimeoutFailsClosedBeforeItsSeek)
        NT_DATA_CASE(nativeRestoreRefusedSeekPublishesOneError)
        NT_CASE(nativeRestoreRefusedQueuedSeekPublishesOneError)
        NT_DATA_CASE(nativeRestoreSeekWatchdogFailsClosed)
        NT_CASE(nativeRestoreEosClearsRestoreAndMute)
        NT_CASE(nonNativeRestoreRefusedSeekPublishesOneError)
        NT_CASE(nativeRestoreDecodeErrorFailsClosed)
        NT_CASE(lateErrorAfterRestoreFailureDoesNotRecover)
        NT_DATA_CASE(endpointReturnDoesNotResumeAfterRestoreFailure)
        NT_CASE(endpointReturnStillResumesAfterArmedRestoreCompletes)
        NT_CASE(failedSongStaysFailedWhenTheOutputLeaves)
        NT_CASE(zeroPositionPrerollDeadlineIsNotARestoreFailure)
        NT_CASE(zeroPositionPrerollErrorIsReportedAsItsPipelineError)
        NT_CASE(nativeRestoreRetargetedToZeroSeeksToZero)
        NT_CASE(transportsNameEndpointsTheirOwnWay)
        NT_CASE(outputStatusIsHonestAboutDestinations)
        NT_CASE(directOpenWaitsForItsCard)
        NT_CASE(missingDirectSinkNeverPlaysElsewhere)
        NT_DATA_CASE(exclusiveSourceReplacement)
        NT_CASE(nativeDsdStartWaitsForItsCard)
        NT_DATA_CASE(exclusivePauseClosesTheDevice)
        NT_CASE(shortSuccessorCannotCancelPendingHandoff)
        NT_CASE(brokenPreparedServiceSongLetsTheCurrentOneFinish)
        NT_CASE(lateStopSuppressionCancelsConsumedSuccessor)
        NT_CASE(aSongAddedBeforeTheWrapIsTheOneThatPlays)
        NT_CASE(gaplessHandoffsCommitEverySuccessorAtZero)
        NT_CASE(startingASongOverDropsItsFingerprint)
        NT_CASE(shortGaplessSongsReportTheirOwnLength)
        NT_CASE(lengthMissedAtAHandoffIsLearnedLater)
        NT_CASE(pipelineRebuildInvalidatesArmedHandoff)
        NT_CASE(pauseDuringArmedHandoffResumesTheAudibleTrack)
        NT_DATA_CASE(cancelledHandoffErrorCannotRestartPreroll)
        NT_CASE(pauseStopsAPipelineThatRefusesReady)
        NT_CASE(playerCorePresentsEveryTrackOnceInAudibleOrder)
        NT_CASE(playNextDuringArmedHandoffChangesTheAudibleSuccessor)
        NT_CASE(damagedSongsDoNotEndPlayback)
        NT_CASE(songsDamagedInTheMiddleDoNotAddUp)
        NT_CASE(hostStreamFetcherContract)
        NT_CASE(retiringPrerollingPipelineDoesNotDeadlock)
        NT_DATA_CASE(hungClosesDoNotBlockTheNextSong)
        NT_CASE(quittingDoesNotWaitForAHungClose)
        NT_CASE(closingWorksWithoutAFreeThread)
        NT_CASE(immediatePauseOnAboutToNeedNextDoesNotDeadlock)
        NT_CASE(nonServiceGaplessBoundaryNeverEmitsSpuriousSeek)
        NT_CASE(signalPathTellsConversionFromPadding)
        NT_CASE(profileFlagsControlSoftVolumeAndReplayGain)
        NT_CASE(dsdSongKeepsItsPlaceWhileTheDeviceIsMissing)
        NT_CASE(completeStreamOpeningIsNotCopiedAgain)
        NT_DATA_CASE(serviceSeekBetweenPrerollAndPlayingIsKept)
        NT_CASE(localRestoreSeekRoutesThroughIssueSeekAndCoalescesScrubs)
        NT_CASE(startPositionHoldsTheOpening)
        NT_DATA_CASE(seekRightAfterAStartIsKept)
        NT_CASE(gstreamerInitUsesPrivateAudioPluginRegistry)
        NT_CASE(startWithoutPipeWireDoesNotHang)
    NT_END_SUITE()

    void initTestCase()
    {
        ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
    }

    void cleanupTestCase()
    {
        ::unsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    void duplicateSourceFailureReportsOnce_data()
    {
        nt::addRow("terminal", false);
        nt::addRow("recovered", true);
    }

    void duplicateSourceFailureReportsOnce()
    {
        const bool recover = nt::fetch<bool>();
        nt::TempDir dir;
        const auto path = dir.filePathString("retry.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 10000));
        const auto audio = nt::readFile(path);
        NT_VERIFY(audio);
        RangeAudioServer server(*audio, 0);
        NT_VERIFY(server.listen());
        const auto url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/track";
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.setSourceIdentity(MediaRef{"example.native", "item"}.toUri(), url);
        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(url);
        NT_TRY_VERIFY(backend.position() > 0);

        auto session = backend.m_hostSession;
        NT_VERIFY(session);
        auto *error = g_error_new_literal(GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_READ, "fixture failure");
        GstMessage *failure;
        {
            const std::lock_guard lock(session->m_appsrcMutex);
            failure = gst_message_new_error(GST_OBJECT(session->m_appsrc), error, nullptr);
        }
        g_error_free(error);
        backend.m_hostPolicyViolation = !recover;
        backend.handleMessage(failure);
        backend.handleMessage(failure);
        gst_message_unref(failure);

        if (recover) {
            NT_TRY_VERIFY(server.offsets.size() == 2 && backend.position() > 1500);
            NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);
            NT_VERIFY(errors.empty());
        } else {
            NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
            NT_COMPARE(errors.size(), std::size_t{1});
        }
        backend.stop();
    }

    void refusalBeforeTheSourceExistsIsReported_data()
    {
        nt::addRow("refused by the server", false);
        nt::addRow("against the delivery policy", true);
    }

    // The worker can learn of a refusal before playbin has made the appsrc. The
    // appsrc has no bus while playbin sets it up, so an error posted then is lost.
    void refusalBeforeTheSourceExistsIsReported()
    {
        const bool policyViolation = nt::fetch<bool>();
        nt::TempDir dir;
        const auto path = dir.filePathString("next.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 10000));
        const auto audio = nt::readFile(path);
        NT_VERIFY(audio);
        RangeAudioServer server(*audio, 0);
        NT_VERIFY(server.listen());
        const auto base = "http://127.0.0.1:" + std::to_string(server.serverPort());
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.setSourceIdentity(MediaRef{"example.native", "refused"}.toUri(), base + "/refused");
        nt::SignalSpy errors(backend.errorOccurred);

        struct Refusal {
            GStreamerPlaybackBackend &backend;
            const bool policyViolation;
            int sources = 0;
        } refusal{backend, policyViolation};
        // An emission hook runs before the backend's own source-setup handler.
        const auto signal = g_signal_lookup("source-setup", G_OBJECT_TYPE(backend.m_playbin));
        const auto hook = g_signal_add_emission_hook(signal, 0,
            +[](GSignalInvocationHint *, guint, const GValue *, gpointer data) -> gboolean {
                auto &state = *static_cast<Refusal *>(data);
                std::shared_ptr<HostStreamSession> session;
                {
                    const std::scoped_lock lock(state.backend.m_mutex);
                    session = state.backend.m_hostSession;
                }
                if (!session || session->m_request.url.ends_with("/next")) return TRUE;
                ++state.sources;
                session->failSession(state.policyViolation, state.policyViolation
                    ? "Media source violates the delivery policy" : "Stream playback failed");
                return TRUE;
            }, &refusal, nullptr);
        const auto removeHook = nt::makeScopeGuard([&] { g_signal_remove_emission_hook(signal, hook); });

        backend.play(base + "/refused");
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 4000);
        NT_VERIFY(refusal.sources > 0);
        NT_COMPARE(errors.size(), std::size_t{1});
        NT_COMPARE(backend.lastErrorCode(), std::string(policyViolation
            ? "delivery_policy_violation" : "source_open_failed"));

        backend.setSourceIdentity(MediaRef{"example.native", "next"}.toUri(), base + "/next");
        backend.play(base + "/next");
        NT_TRY_VERIFY(backend.position() > 0);
        NT_COMPARE(errors.size(), std::size_t{1});
        backend.stop();
    }

    void toggleDuringStartupSeekKeepsPause()
    {
        nt::TempDir dir;
        const auto path = dir.filePathString("seek.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 30000));
        DelayedServiceResolver resolver;
        resolver.original = fileUrlStd(path);
        auto *backend = new GStreamerPlaybackBackend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend->setProfile(profile);
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.native", "item"}.toUri();
        player.resetQueue({track});
        player.playAt(0);

        // Observe playback before the runtime drains the first PLAYING message.
        GstState state = GST_STATE_NULL;
        gst_element_get_state(backend->m_playbin, &state, nullptr, 3 * GST_SECOND);
        NT_COMPARE(state, GST_STATE_PLAYING);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        player.seekTo(12000);
        NT_COMPARE(backend->m_pendingSeekMs, std::int64_t{12000});
        player.togglePlayPause();
        NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
        NT_COMPARE(backend->resumePosition(), std::int64_t{12000});
        player.togglePlayPause();
        NT_TRY_VERIFY(backend->position() > 12150);
        player.stop();
    }

    void networkContinuationDripAndHold()
    {
        nt::TempDir dir;
        const auto audioPath = dir.filePathString("drip.wav");
        NT_VERIFY(writeToneWav(audioPath, 440.0, 3000));
        const auto bytesOpt = nt::readFile(audioPath);
        NT_VERIFY(bytesOpt.has_value());
        const std::string bytes = *bytesOpt;
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/drip";
        GStreamerPlaybackBackend backend;
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        const auto previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restore = nt::makeScopeGuard([previousCollecting] { PlaybackTiming::collecting = previousCollecting; });
        const auto attempt = PlaybackTiming::request();
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setContinuationStallTimeoutMs(350);
        backend.setTimingAttempt(attempt);
        backend.setSourceIdentity(MediaRef{"example.drip", "song"}.toUri(),
                                  url);
        backend.play(url);
        NT_TRY_VERIFY(server.hasPendingConnections());
        auto *socket = server.nextPendingConnection();
        NT_TRY_VERIFY(socket->canReadLine());
        (void)socket->readAll();
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                      + std::to_string(bytes.size()) + "\r\n\r\n" + bytes.substr(0, 1024));
        socket->flush();
        const auto hasStage = [attempt](std::string_view stage) {
            const auto plays = muzaiten::native::getArrayOrEmpty(TimingHistory::instance().playback(
                PlaybackTiming::attemptToken(attempt), false), "plays");
            if (plays.empty()) return false;
            for (const auto &row : muzaiten::native::getArrayOrEmpty(plays.front(), "rows"))
                if (muzaiten::native::getString(row, "stage") == stage) return true;
            return false;
        };
        NT_TRY_VERIFY(hasStage("source-first-buffer"));
        NT_VERIFY(!hasStage("network-continuation-progress"));
        socket->write(bytes.substr(1024, 8000));
        socket->flush();
        NT_TRY_VERIFY(hasStage("fetcher-continuation-stalled"));
        NT_VERIFY(!hasStage("network-continuation-progress"));
        socket->write(bytes.substr(9024));
        socket->disconnectFromHost();
    }

    void stalledHttpOpenPausesUntilExplicitPlay()
    {
        const bool previousCollecting = std::exchange(PlaybackTiming::collecting, true);
        const auto restore = nt::makeScopeGuard([previousCollecting] { PlaybackTiming::collecting = previousCollecting; });
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        resolver.connectionId = "fixture-account";
        resolver.original = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/audio";
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        nt::SignalSpy reports(player.playbackSessionEvent);
        nt::SignalSpy skipped(player.trackStartSkipped);
        Track track;
        track.path = MediaRef{"example.native", "item"}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_VERIFY(server.hasPendingConnections());
        auto *socket = server.nextPendingConnection();
        NT_TRY_VERIFY(socket->canReadLine());
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: 64000\r\n\r\n");
        socket->flush();
        // The deadline targets a missing body after the worker accepted the headers.
        NT_TRY_VERIFY(hasOkStage(backend->m_currentTimingAttempt, "source-headers"));
        NT_VERIFY(backend->m_transitionTimer.isActive());
        backend->m_transitionTimer.start(30);
        player.play();
        NT_VERIFY(backend->m_transitionTimer.remainingTime() <= 30);
        NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
        NT_VERIFY(!backend->hasSource());
        NT_VERIFY(!backend->m_pollTimer.isActive());
        NT_COMPARE(player.playbackStallReason(), std::string("Playback timed out waiting for audio"));
        NT_COMPARE(player.queueIndex(), 0);
        NT_COMPARE(skipped.size(), std::size_t{0});
        NT_COMPARE(std::ranges::count_if(reports, [](const auto &args) {
            return std::get<0>(args).kind == PlaybackSessionEvent::Kind::Ended;
        }), 1);
        const auto terminal = std::get<0>(reports.last());
        NT_COMPARE(terminal.endReason, PlaybackSessionEvent::EndReason::Error);
        NT_COMPARE(terminal.error, std::string("stream_start_timeout"));
        const auto reason = player.playbackStallReason();
        resolver.invalidate("other.extension", {}, {}, "extension_disabled");
        resolver.invalidate("example.native", "other-account", {},
                            "signed_out");
        NT_COMPARE(player.playbackStallReason(), reason);
        player.resumeCurrentAfterOutputSwitch(0, 0, true);
        NT_COMPARE(resolver.resolutions, 1);

        nt::TempDir dir;
        const std::string retryPath = dir.filePathString("retry.wav");
        resolver.original = fileUrlStd(retryPath);
        NT_VERIFY(writeToneWav(retryPath, 440.0, 2000));
        nt::SignalSpy rendered(backend->firstAudioRendered);
        player.play();
        NT_TRY_VERIFY(backend->position() > 0);
        NT_TRY_COMPARE(rendered.size(), std::size_t{1});
        NT_COMPARE(player.queueIndex(), 0);
        NT_COMPARE(resolver.resolutions, 2);
        NT_VERIFY(player.playbackStallReason().empty());
    }

    void openDeadlineChecksPipelineWhenBusNotificationsAreMissing()
    {
        nt::TempDir dir;
        const auto audioPath = dir.filePathString("audio.wav");
        const auto url = fileUrlStd(audioPath);
        NT_VERIFY(writeToneWav(audioPath, 440.0, 4000));
        GStreamerPlaybackBackend backend;
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.setSourceIdentity(MediaRef{"example.native", "item"}.toUri(),
                                  url);
        backend.play(url);
        backend.m_pollTimer.stop();
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 2 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PLAYING);
        auto *bus = gst_element_get_bus(backend.m_playbin);
        gst_bus_set_flushing(bus, TRUE);
        gst_bus_set_flushing(bus, FALSE);
        gst_object_unref(bus);
        NT_VERIFY(backend.m_waitingForTargetState);
        backend.m_transitionTimer.start(30);
        NT_TRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        NT_VERIFY(backend.hasSource());
        NT_TRY_VERIFY(backend.position() >= 200);
    }

    void repeatedServiceTransportRequest_data()
    {
        nt::addRow("play-while-playing", false);
        nt::addRow("pause-while-paused", true);
    }

    void repeatedServiceTransportRequest()
    {
        const auto paused = nt::fetch<bool>();
        nt::TempDir dir;
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        const std::string audioPath = dir.filePathString("audio.wav");
        resolver.original = fileUrlStd(audioPath);
        NT_VERIFY(writeToneWav(audioPath, 440.0, 10000));
        auto *backend = new GStreamerPlaybackBackend;
        backend->m_serviceOpenTimeoutMs = 1000;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = false;
        backend->setProfile(profile);
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.native", "item"}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_VERIFY(backend->position() >= 300);
        const auto session = player.currentPlaybackSessionId();
        const auto lease = player.activeSource().lease;
        if (paused) {
            backend->pause();
            NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            backend->pause();
        } else {
            player.play();
        }
        const std::int64_t held = backend->position();
        NT_VERIFY(!backend->m_transitionTimer.isActive());
        if (!paused) NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() > held + 150, 1000);
        NT_WAIT(1250);
        NT_COMPARE(player.currentPlaybackSessionId(), session);
        NT_COMPARE(player.activeSource().lease, lease);
        NT_COMPARE(resolver.resolutions, 1);
        NT_VERIFY(backend->hasSource());
        NT_VERIFY(player.playbackStallReason().empty());
        NT_COMPARE(backend->state(), paused ? PlaybackBackend::State::Paused : PlaybackBackend::State::Playing);
        if (paused) NT_VERIFY(std::abs(backend->position() - held) < 250);
        else NT_VERIFY(backend->position() >= held + 900);
    }

    void bufferingAfterServiceSeek_data()
    {
        nt::addRow("slow-healthy", 0, 900);
        nt::addRow("stalled", 0, -1);
        nt::addRow("healthy-after-gap", 1500, 900);
    }

    void bufferingAfterServiceSeek()
    {
        const auto [waitBeforeSeekMs, seekDelayMs] = nt::fetch<int, int>();
        nt::TempDir dir;
        const std::string wavPath = dir.filePathString("audio.wav");
        NT_VERIFY(writeToneWav(wavPath, 440.0, 20000));
        const auto wavBytesOpt = nt::readFile(wavPath);
        NT_VERIFY(wavBytesOpt.has_value());
        const std::string wavBytes = *wavBytesOpt;
        RangeAudioServer server(wavBytes, seekDelayMs);
        NT_VERIFY(server.listen());
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        resolver.connectionId = "fixture-account";
        resolver.original = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/audio";
        resolver.representation = {StreamRepresentation::Mode::Ranged, wavBytes.size(),
                                   "\"range-v1\"", {}};
        auto *backend = new GStreamerPlaybackBackend;
        backend->m_serviceProgressTimeoutMs = 2000;
        if (waitBeforeSeekMs > 0) {
            // Allow the pre-seek stall gap to elapse without auto-reopening so the
            // seek itself drives the Range request and resets the progress timer.
            backend->setContinuationStallTimeoutMs(waitBeforeSeekMs + 1500);
        }
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        nt::SignalSpy reports(player.playbackSessionEvent);
        nt::SignalSpy skipped(player.trackStartSkipped);
        Track track;
        track.path = MediaRef{"example.native", "item"}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_VERIFY(backend->position() >= 300);
        const auto session = player.currentPlaybackSessionId();
        NT_WAIT(waitBeforeSeekMs);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        ElapsedTimer elapsed;
        elapsed.start();
        nt::SignalSpy states(backend->stateChanged);
        nt::SignalSpy positions(backend->positionChanged);
        player.seekTo(15000);
        NT_TRY_VERIFY(server.offsets.size() >= 2);
        if (seekDelayMs < 0) {
            NT_VERIFY(nt::waitFor([&] { return !backend->hasSource(); }, 5000));
            NT_VERIFY(elapsed.elapsed() >= 2000);
            NT_COMPARE(backend->state(), PlaybackBackend::State::Paused);
            NT_COMPARE(backend->position(), std::int64_t{15000});
            NT_COMPARE(player.playbackStallReason(), std::string("Playback timed out after audio stopped"));
            nt::SignalSpy changed(player.playbackStallChanged);
            resolver.invalidate("example.native", "fixture-account", {},
                                "signed_out");
            NT_VERIFY(player.playbackStallReason().empty());
            NT_COMPARE(changed.count(), std::size_t{1});
        } else {
            NT_VERIFY(nt::waitFor([&] { return backend->position() > 15200; }, seekDelayMs + 2500));
            NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
            NT_COMPARE(player.currentPlaybackSessionId(), session);
            NT_VERIFY(player.playbackStallReason().empty());
        }
        NT_COMPARE(std::ranges::count_if(states, [](const auto &args) {
            return std::get<0>(args) == PlaybackBackend::State::Paused;
        }), seekDelayMs < 0 ? 1 : 0);
        for (const auto &args : positions) NT_VERIFY(std::get<0>(args) >= 15000);
        NT_COMPARE(server.offsets, (std::vector<std::int64_t>{0, 240044}));
        NT_COMPARE(skipped.size(), std::size_t{0});
        int ended = 0;
        for (const auto &report : reports) {
            const auto event = std::get<0>(report);
            if (event.kind != PlaybackSessionEvent::Kind::Ended) continue;
            ++ended;
            NT_COMPARE(event.sessionId, session);
            NT_COMPARE(event.error, std::string("stream_stalled"));
            NT_COMPARE(event.endReason, PlaybackSessionEvent::EndReason::Error);
        }
        NT_COMPARE(ended, seekDelayMs < 0 ? 1 : 0);
    }

    void terminalStallObserverCanPlayAnotherOccurrence()
    {
        nt::TempDir dir;
        DelayedServiceResolver resolver;
        resolver.grantLease = true;
        const std::string audioPath = dir.filePathString("audio.wav");
        resolver.original = fileUrlStd(audioPath);
        NT_VERIFY(writeToneWav(audioPath, 440.0, 4000));
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        Track track;
        track.path = MediaRef{"example.native", "item"}.toUri();
        player.resetQueue({track, track});
        player.playAt(0);
        NT_TRY_VERIFY(backend->position() > 0);
        const auto second = player.queue().at(1).queueOccurrenceId;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &event) {
            if (event.kind == PlaybackSessionEvent::Kind::Ended && event.error == "stream_stalled")
                player.playAt(1);
        });
        backend->failServiceDelivery(true);
        NT_COMPARE(player.queueIndex(), 1);
        NT_COMPARE(player.activeSource().lease.occurrenceId, second);
        NT_VERIFY(player.playbackStallReason().empty());
        NT_TRY_VERIFY(backend->position() > 0);
    }

    void streamErrorWhileReplacementIsPending_data()
    {
        nt::addRow("leased", true, false);
        nt::addRow("optional-lease", false, false);
        nt::addRow("seek-during-recovery", true, true);
    }

    void streamErrorWhileReplacementIsPending()
    {
        const auto [grantLease, seekDuringRecovery] = nt::fetch<bool, bool>();
        nt::TempDir dir;
        DelayedServiceResolver resolver;
        resolver.grantLease = grantLease;
        const std::string firstPath = dir.filePathString("first.wav");
        const std::string replPath = dir.filePathString("replacement.wav");
        resolver.original = fileUrlStd(firstPath);
        resolver.replacement = fileUrlStd(replPath);
        NT_VERIFY(writeToneWav(firstPath, 440.0, 8000));
        NT_VERIFY(writeToneWav(replPath, 660.0, 8000));
        struct Opens {
            std::mutex mutex;
            std::vector<std::string> urls;
        } opens;
        auto *backend = new GStreamerPlaybackBackend;
        std::vector<std::pair<GstElement *, gulong>> observedPipelines;
        const auto observePipeline = [&] {
            auto *pipeline = backend->m_playbin;
            if (!pipeline || (!observedPipelines.empty() && observedPipelines.back().first == pipeline)) return;
            gst_object_ref(pipeline);
            const auto handler = g_signal_connect(pipeline, "source-setup",
                G_CALLBACK(+[](GstElement *, GstElement *source, gpointer data) {
                    auto &seen = *static_cast<Opens *>(data);
                    if (!GST_IS_URI_HANDLER(source)) return;
                    const auto uri = gst_uri_handler_get_uri(GST_URI_HANDLER(source));
                    const std::lock_guard lock(seen.mutex);
                    seen.urls.push_back(std::string(uri));
                    g_free(uri);
                }), &opens);
            observedPipelines.push_back({pipeline, handler});
        };
        observePipeline();
        backend->technicalInfoChanged.connect([observePipeline](const std::string &) { observePipeline(); });
        PlayerCore player(backend);
        const auto disconnectSource = nt::makeScopeGuard([&] {
            for (const auto &[pipeline, handler] : observedPipelines) {
                g_signal_handler_disconnect(pipeline, handler);
                gst_object_unref(pipeline);
            }
        });
        const auto opened = [&] {
            const std::lock_guard lock(opens.mutex);
            return opens.urls;
        };
        player.setClock([&] { return resolver.now; });
        player.setMediaResolver(&resolver);
        nt::SignalSpy reports(player.playbackSessionEvent);
        nt::SignalSpy errors(backend->errorOccurred);
        Track track;
        track.path = MediaRef{"example.native", "item"}.toUri();
        player.resetQueue({track});
        player.playAt(0);
        NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        NT_TRY_VERIFY(backend->position() >= 400);
        NT_COMPARE(opened(), std::vector<std::string>{resolver.original});
        NT_COMPARE(resolver.admissions.size(), std::size_t{1});
        const auto session = resolver.admissions.front().sessionId;
        NT_COMPARE(player.currentPlaybackSessionId(), session);

        player.setQualityPolicy({QualityPolicy::Mode::Strict, {.bitDepth = 24}});
        NT_VERIFY(resolver.replace);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        const auto held = backend->position();
        auto *error = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_DECODE, "synthetic stream failure");
        NT_VERIFY(gst_element_post_message(backend->m_playbin,
            gst_message_new_error(GST_OBJECT(backend->m_playbin), error, nullptr)));
        g_error_free(error);
        backend->pollBus();
        NT_VERIFY(!backend->hasSource());
        backend->pause();
        NT_WAIT(10);
        NT_COMPARE(opened(), std::vector<std::string>{resolver.original});
        NT_COMPARE(resolver.resolutions, 2);
        NT_COMPARE(errors.size(), std::size_t{0});
        NT_COMPARE(player.currentPlaybackSessionId(), session);

        std::int64_t target = held;
        if (seekDuringRecovery) {
            player.seekTo(4000);
            player.seekRelative(-500);
            target = 3500;
        }
        nt::SignalSpy positions(backend->positionChanged);
        std::exchange(resolver.replace, {})();
        NT_TRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
        NT_TRY_VERIFY(backend->position() >= target + 200);
        const auto firstProgress = std::ranges::find_if(positions, [](const auto &sample) {
            return std::get<0>(sample) > 0;
        });
        NT_VERIFY(firstProgress != positions.end());
        NT_VERIFY(std::abs(std::get<0>(*firstProgress) - target) < 400);
        NT_COMPARE(opened(), (std::vector<std::string>{resolver.original, resolver.replacement}));
        NT_COMPARE(player.currentPlaybackSessionId(), session);
        NT_COMPARE(resolver.admissions.size(), std::size_t{1});
        player.stop();
        NT_COMPARE(errors.size(), std::size_t{0});
        std::vector<PlaybackSessionEvent> terminals;
        for (const auto &report : reports) {
            const auto event = std::get<0>(report);
            if (event.kind == PlaybackSessionEvent::Kind::Ended) terminals.push_back(event);
        }
        NT_COMPARE(terminals.size(), std::size_t{1});
        NT_COMPARE(terminals.front().sessionId, session);
        NT_COMPARE(terminals.front().endReason, PlaybackSessionEvent::EndReason::Stopped);
    }

    void releasingPauseRestoresPositionOnTheCorrectSinkState_data()
    {
        nt::addRow("native", true);
        nt::addRow("other-sink", false);
    }

    void releasingPauseRestoresPositionOnTheCorrectSinkState()
    {
        const auto native = nt::fetch<bool>();
        nt::TempDir dir;
        const std::string tone = dir.filePathString("resume.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        struct Observation {
            GstElement *pipeline = nullptr;
            std::atomic<int> flushState{GST_STATE_NULL};
            std::atomic<bool> muted{false};
        } observation;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        const std::int64_t held = backend.m_resumePositionMs;
        NT_VERIFY(held >= 400);
        GstState state = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &state, nullptr, 0);
        NT_COMPARE(state, GST_STATE_READY);
        // The silent sink exercises transport ordering without a sound server.
        if (native) {
            backend.m_sinkFactory = "pipewiresink";
        }
        observation.pipeline = backend.m_playbin;
        GstPad *pad = gst_element_get_static_pad(backend.m_audioSink, "sink");
        gst_pad_add_probe(pad,
                          static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_EVENT_FLUSH),
                          [](GstPad *, GstPadProbeInfo *info, gpointer data) -> GstPadProbeReturn {
                              auto *observed = static_cast<Observation *>(data);
                              if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_FLUSH_START) {
                                  GstState current = GST_STATE_NULL;
                                  gst_element_get_state(observed->pipeline, &current, nullptr, 0);
                                  observed->flushState.store(current);
                                  gboolean muted = FALSE;
                                  g_object_get(G_OBJECT(observed->pipeline), "mute", &muted, nullptr);
                                  observed->muted.store(muted);
                              }
                              return GST_PAD_PROBE_OK;
                          }, &observation, nullptr);
        gst_object_unref(pad);
        nt::SignalSpy positions(backend.positionChanged);
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= held + 150, 3000);
        NT_COMPARE(observation.flushState.load(), native ? GST_STATE_PLAYING : GST_STATE_PAUSED);
        NT_COMPARE(observation.muted.load(), native);
        for (const auto &position : positions) {
            NT_VERIFY(std::get<0>(position) >= held - 250);
        }
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        NT_VERIFY(backend.m_profile.releaseSinkOnPause);
        backend.stop();
    }

    void releasedPauseStopsPolling()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("idle.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        backend.play(fileUrlStd(tone));
        NT_TRY_VERIFY(backend.position() > 300);
        NT_VERIFY(backend.m_pollTimer.isActive());
        backend.pause();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        NT_VERIFY(backend.m_softPaused);
        NT_VERIFY(!backend.m_pollTimer.isActive());

        const std::int64_t held = backend.position();
        backend.seek(12'000);
        NT_WAIT(250);
        NT_VERIFY(!backend.m_pollTimer.isActive());
        NT_COMPARE(backend.position(), std::int64_t{12'000});
        NT_VERIFY(held < 12'000);
        backend.resume();
        NT_TRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        NT_TRY_VERIFY(backend.position() > 12'300);
        NT_VERIFY(backend.m_pollTimer.isActive());
        backend.stop();
    }

    void nativeRestoreKeepsTheLatestPauseAndSeekIntent_data()
    {
        nt::addRow("release", true);
        nt::addRow("keep-open", false);
    }

    void nativeRestoreKeepsTheLatestPauseAndSeekIntent()
    {
        const auto release = nt::fetch<bool>();
        nt::TempDir dir;
        const std::string tone = dir.filePathString("intent.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = release;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.m_sinkFactory = "pipewiresink";
        nt::SignalSpy positions(backend.positionChanged);
        backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Playing);
        backend.seek(6000);
        NT_COMPARE(backend.position(), std::int64_t{6000});
        NT_VERIFY(!positions.empty());
        NT_COMPARE(std::get<0>(positions.last()), std::int64_t{6000});
        backend.pause();
        // PAUSED also occurs during muted preroll, before the seek and optional release.
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Paused
                                   && !backend.m_nativePositionRestore, 3000);
        NT_VERIFY(std::abs(backend.position() - 6000) < 250);
        GstState state = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &state, nullptr, 0);
        NT_COMPARE(state, release ? GST_STATE_READY : GST_STATE_PAUSED);
        NT_WAIT(200);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        NT_VERIFY(std::abs(backend.position() - 6000) < 250);
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 6150, 3000);
        backend.stop();
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
    }

    void nativeRestoreCanReloadPausedAndCancelForAnotherTrack()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("reload.wav");
        const std::string next = dir.filePathString("next.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        NT_VERIFY(writeToneWav(next, 660.0, 30'000));
        GStreamerPlaybackBackend backend;
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.prepareNext(fileUrlStd(next));
        backend.m_sinkFactory = "pipewiresink";
        backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Paused);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        NT_VERIFY(std::abs(backend.position() - 5000) < 250);
        NT_VERIFY(backend.m_preparedUri.ends_with("next.wav"));
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.pause();
        backend.resume();
        backend.stop();
        backend.play(fileUrlStd(next));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 300, 3000);
        NT_VERIFY(backend.position() < 3000);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        backend.stop();
    }

    void nativeRestoreResumesBeforeTheFirstPlayingMessageIsDrained()
    {
        nt::TempDir dir;
        const auto tone = dir.filePathString("resume.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        backend.play(fileUrlStd(tone));

        // Let playback start between bus polls. Only the first preroll has
        // been consumed when the user reloads the track.
        GstState state = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &state, nullptr, 3 * GST_SECOND);
        NT_COMPARE(state, GST_STATE_PLAYING);
        auto *bus = gst_element_get_bus(backend.m_playbin);
        auto *done = gst_bus_pop_filtered(bus, GST_MESSAGE_ASYNC_DONE);
        gst_object_unref(bus);
        NT_VERIFY(done);
        gst_message_unref(done);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);

        backend.m_sinkFactory = "pipewiresink";
        NT_VERIFY(backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Paused));
        gst_element_get_state(backend.m_playbin, &state, nullptr, 3 * GST_SECOND);
        NT_COMPARE(state, GST_STATE_PAUSED);
        NT_VERIFY(backend.m_nativePositionRestore);
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 5150, 3000);
        backend.stop();
    }

    // The transition deadline passes while the restore still waits for its
    // first seek. The handler is invoked directly instead of waiting out the
    // 15 s deadline, then the queued preroll is released through the bus.
    void nativeRestoreTimeoutFailsClosedBeforeItsSeek()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("timeout.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        nt::SignalSpy errors(backend.errorOccurred);
        backend.seek(5000);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);
        backend.seek(6000);
        backend.handleTargetTransitionTimeout();

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_nativePositionRestore);
        NT_VERIFY(backend.m_pendingSeekMs < 0);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);

        // The stale preroll completes after the deadline. It must neither
        // restore the held position nor publish a transport state.
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(errors.count(), std::size_t{1});

        // The released stream keeps the latest requested position, so resume
        // restores 6000 ms rather than starting from zero.
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 6150, 3000);
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        backend.stop();
    }

    // The restore seek is refused by a pipeline that cannot seek. The pipeline
    // is taken to NULL before the preroll completes, so gst_element_seek_simple
    // reports failure; the PAUSED-to-PLAYING completion that would issue the
    // seek is then delivered to the handler directly, since NULL cancels the
    // real preroll before it can post it.
    void nativeRestoreRefusedSeekPublishesOneError_data()
    {
        nt::addRow("publish", false);
        nt::addRow("stop-in-callback", true);
    }

    void nativeRestoreRefusedSeekPublishesOneError()
    {
        const auto stopInCallback = nt::fetch<bool>();
        nt::TempDir dir;
        const std::string tone = dir.filePathString("refused.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        const std::string playing = "state:" + std::to_string(static_cast<int>(PlaybackBackend::State::Playing));
        const std::string error = "error";
        std::vector<std::string> log;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        backend.stateChanged.connect([&log](PlaybackBackend::State state) {
            log.push_back("state:" + std::to_string(static_cast<int>(state)));
        });
        backend.errorOccurred.connect([&backend, &log, stopInCallback](const std::string &, PlaybackBackend::OutputFailure) {
            log.push_back("error");
            if (stopInCallback) {
                backend.stop();
            }
        });
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *preroll = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(preroll);
        gst_message_unref(preroll);

        NT_COMPARE(std::ranges::count(log, error), 1);
        NT_VERIFY(std::find(std::find(log.begin(), log.end(), error) + 1, log.end(), playing) == log.end());
        NT_COMPARE(backend.state(),
                 stopInCallback ? PlaybackBackend::State::Stopped : PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_seekInFlight);
        NT_VERIFY(!backend.m_nativePositionRestore);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        NT_COMPARE(std::ranges::count(log, error), 1);
        NT_COMPARE(backend.state(),
                 stopInCallback ? PlaybackBackend::State::Stopped : PlaybackBackend::State::Error);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
    }

    // The first restore seek is accepted and a newer retarget queues behind it.
    // When the source refuses the retarget, the restore still owes the newest
    // position, and the failure keeps that position as the resume point.
    void nativeRestoreRefusedQueuedSeekPublishesOneError()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("queued.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        const std::string playing = "state:" + std::to_string(static_cast<int>(PlaybackBackend::State::Playing));
        const std::string error = "error";
        std::vector<std::string> log;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        backend.stateChanged.connect([&log](PlaybackBackend::State state) {
            log.push_back("state:" + std::to_string(static_cast<int>(state)));
        });
        backend.errorOccurred.connect([&log](const std::string &, PlaybackBackend::OutputFailure) {
            log.push_back("error");
        });
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);

        // The preroll completes, PLAYING starts the restore, and the seek it
        // issues is accepted by the playing pipeline.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PAUSED);
        GstMessage *prerolled = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(prerolled);
        gst_message_unref(prerolled);
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PLAYING);
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(started);
        gst_message_unref(started);
        NT_VERIFY(backend.m_seekInFlight);
        NT_VERIFY(backend.m_nativePositionRestore);

        const std::int64_t latest = 6000;
        backend.seek(latest);
        NT_COMPARE(backend.m_queuedSeekMs, latest);
        // NULL refuses the queued seek; its completion is delivered directly.
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *completed = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(completed);
        gst_message_unref(completed);

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(std::find(std::find(log.begin(), log.end(), error) + 1, log.end(), playing) == log.end());
        NT_COMPARE(backend.m_resumePositionMs, latest);
        NT_VERIFY(backend.m_softPaused);
        NT_VERIFY(!backend.m_seekInFlight);
        NT_VERIFY(!backend.m_nativePositionRestore);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);

        // The released stream keeps the newest position, so resume restores it.
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > latest + 150, 3000);
        backend.stop();
    }

    // A stalled flushing seek during a native PipeWire restore must fail closed
    // instead of reloading on every watchdog tick (which would extend the
    // transition deadline indefinitely and flip play/pause intent).
    void nativeRestoreSeekWatchdogFailsClosed_data()
    {
        nt::addRow("resume-from-soft-pause", false, true);
        nt::addRow("pause-during-restore-release", true, true);
        nt::addRow("pause-during-restore-keep-open", true, false);
    }

    void nativeRestoreSeekWatchdogFailsClosed()
    {
        const auto [pauseDuringRestore, releaseOnPause] = nt::fetch<bool, bool>();
        nt::TempDir dir;
        const std::string tone = dir.filePathString("watchdog.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = releaseOnPause;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        nt::SignalSpy errors(backend.errorOccurred);

        std::int64_t expectedOwed = 0;
        if (pauseDuringRestore) {
            backend.m_sinkFactory = "pipewiresink";
            backend.reloadCurrentAtPosition(5000, PlaybackBackend::State::Playing);
            expectedOwed = 5000;
        } else {
            backend.pause();
            backend.m_sinkFactory = "pipewiresink";
            backend.seek(5000);
            backend.resume();
            expectedOwed = 6500;
        }
        NT_VERIFY(backend.m_nativePositionRestore);

        // Drive preroll to PLAYING so GST_MESSAGE_STATE_CHANGED arms issueSeek()
        // and the seek watchdog while m_nativePositionRestore is active.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PAUSED);
        GstMessage *prerolled = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(prerolled);
        gst_message_unref(prerolled);
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PLAYING);
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(started);
        gst_message_unref(started);
        NT_VERIFY(backend.m_seekInFlight);
        NT_VERIFY(backend.m_nativePositionRestore);
        NT_VERIFY(backend.m_seekWatchdog.isActive());

        if (pauseDuringRestore) {
            backend.pause();
            NT_COMPARE(backend.m_targetState, PlaybackBackend::State::Paused);
            NT_COMPARE(backend.m_nativeRestoreRelease, releaseOnPause);
        } else {
            backend.seek(expectedOwed);
            NT_COMPARE(backend.m_queuedSeekMs, expectedOwed);
        }

        backend.handleSeekWatchdogTimeout();

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_nativePositionRestore);
        NT_VERIFY(!backend.m_nativeRestoreRelease);
        NT_VERIFY(!backend.m_seekInFlight);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{-1});
        NT_COMPARE(backend.m_queuedSeekMs, std::int64_t{-1});
        NT_VERIFY(!backend.m_waitingForTargetState);
        NT_VERIFY(!backend.m_transitionTimer.isActive());
        NT_VERIFY(!backend.m_seekWatchdog.isActive());
        NT_VERIFY(backend.m_softPaused);
        NT_COMPARE(backend.m_resumePositionMs, expectedOwed);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);

        // Stale bus events must not revive audible playback or loop reloads.
        NT_WAIT(200);
        backend.pollBus();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_VERIFY(!backend.m_nativePositionRestore);

        // An explicit resume retries from the newest owed position.
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > expectedOwed + 150, 3000);
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        backend.stop();
    }

    // Reaching EOS while a native PipeWire position restore is armed clears
    // pending-seek bookkeeping, restore flags, and playbin mute before
    // publishing Stopped/finished.
    void nativeRestoreEosClearsRestoreAndMute()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("eos-restore.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 1500));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";

        // Pre-seek EOS: mute and restore state must be cleared before finished() fires.
        backend.seek(900);
        backend.resume();
        backend.pause();
        NT_VERIFY(backend.m_nativePositionRestore);
        NT_VERIFY(backend.m_nativeRestoreRelease);
        NT_VERIFY(backend.m_pendingSeekMs >= 0);

        bool mutedAtFinished = true;
        bool restoreArmedAtFinished = true;
        std::int64_t pendingSeekAtFinished = 0;
        nt::SignalSpy finished(backend.finished);
        auto conn = backend.finished.connectScoped([&]() {
            gboolean muted = TRUE;
            g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
            mutedAtFinished = muted;
            restoreArmedAtFinished = backend.m_nativePositionRestore || backend.m_nativeRestoreRelease;
            pendingSeekAtFinished = backend.m_pendingSeekMs;
        });

        GstMessage *eos = gst_message_new_eos(GST_OBJECT(backend.m_playbin));
        backend.handleMessage(eos);
        gst_message_unref(eos);

        NT_COMPARE(finished.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(!mutedAtFinished);
        NT_VERIFY(!restoreArmedAtFinished);
        NT_COMPARE(pendingSeekAtFinished, std::int64_t{-1});
        NT_VERIFY(!backend.m_seekInFlight);

        // Real pipeline EOS: a restore seek targeting past the end of a short
        // track finishes cleanly with mute lifted and restore flags cleared.
        conn.disconnect();
        finished.clear();
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        backend.seek(5000);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);

        NT_TRY_COMPARE_WITH_TIMEOUT(finished.count(), std::size_t{1}, 5000);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(!backend.m_nativePositionRestore);
        NT_VERIFY(!backend.m_nativeRestoreRelease);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{-1});
        NT_VERIFY(!backend.m_seekInFlight);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        backend.stop();
    }

    // A restore on a sink without a native seek path owes its position until the
    // PAUSED preroll accepts the positive seek. A refused seek fails the restore,
    // and PLAYING is never requested without the held position.
    void nonNativeRestoreRefusedSeekPublishesOneError()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("refused-other.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        const std::string playing = "state:" + std::to_string(static_cast<int>(PlaybackBackend::State::Playing));
        const std::string error = "error";
        std::vector<std::string> log;
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        const std::int64_t held = backend.m_resumePositionMs;
        NT_VERIFY(held >= 400);
        backend.stateChanged.connect([&log](PlaybackBackend::State state) {
            log.push_back("state:" + std::to_string(static_cast<int>(state)));
        });
        backend.errorOccurred.connect([&log](const std::string &, PlaybackBackend::OutputFailure) {
            log.push_back("error");
        });
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_VERIFY(!backend.m_nativePositionRestore);
        NT_COMPARE(backend.m_pendingSeekMs, held);

        // NULL refuses the preroll's seek; its ASYNC_DONE is delivered directly.
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *prerolled = gst_message_new_async_done(GST_OBJECT(backend.m_playbin),
                                                           GST_CLOCK_TIME_NONE);
        backend.handleMessage(prerolled);
        gst_message_unref(prerolled);

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(std::find(std::find(log.begin(), log.end(), error) + 1, log.end(), playing) == log.end());
        NT_COMPARE(backend.m_resumePositionMs, held);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{-1});
        NT_VERIFY(backend.m_softPaused);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);
        backend.pollBus();
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);

        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 150, 3000);
        backend.stop();
    }

    // A pipeline error during the restore whose in-place recovery is declined
    // (a repeat error at the same spot) must release the restore it interrupts.
    void nativeRestoreDecodeErrorFailsClosed()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("decode.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        nt::SignalSpy errors(backend.errorOccurred);
        backend.seek(5000);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);
        backend.m_lastRecoveryUri = backend.m_playingUri;
        backend.m_lastRecoveryPositionMs = backend.m_positionMs;
        GError *error = g_error_new_literal(GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "decode failure");
        GstMessage *message = gst_message_new_error(GST_OBJECT(backend.m_playbin), error, "probe");
        g_error_free(error);
        backend.handleMessage(message);
        gst_message_unref(message);

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(std::get<0>(errors.first()), std::string("decode failure"));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_nativePositionRestore);
        gboolean muted = TRUE;
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);

        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 5150, 3000);
        g_object_get(G_OBJECT(backend.m_playbin), "mute", &muted, nullptr);
        NT_VERIFY(!muted);
        backend.stop();
    }

    // A pipeline error queued behind a refused restore seek belongs to a failure
    // that was already reported. It must not reload the source; playback starts
    // again only through an explicit resume.
    void lateErrorAfterRestoreFailureDoesNotRecover()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("late-error.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        const std::int64_t held = backend.m_resumePositionMs;
        nt::SignalSpy errors(backend.errorOccurred);
        nt::SignalSpy technical(backend.technicalInfoChanged);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);
        gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        backend.handleMessage(started);
        gst_message_unref(started);
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        // No recovery is on record, so nothing else declines the late error.
        NT_VERIFY(backend.m_lastRecoveryUri.empty());

        // The same failed preroll also left a pipeline error on the bus.
        GError *error = g_error_new_literal(GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "late failure");
        GstMessage *late = gst_message_new_error(GST_OBJECT(backend.m_playbin), error, "probe");
        g_error_free(error);
        gst_element_post_message(backend.m_playbin, late);
        backend.pollBus();

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(backend.m_targetState, PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_waitingForTargetState);
        NT_VERIFY(backend.m_softPaused);
        NT_COMPARE(backend.m_resumePositionMs, held);
        int recoveries = 0;
        for (const auto &info : technical) {
            recoveries += std::get<0>(info).starts_with("Recovered") ? 1 : 0;
        }
        NT_COMPARE(recoveries, 0);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);

        // Only an explicit resume starts playback again, at the held position.
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 150, 3000);
        backend.stop();
    }

    // The preferred output leaves while a held restore is armed, and the restore then
    // fails. The failure ends the output wait, so the output's return changes nothing.
    void endpointReturnDoesNotResumeAfterRestoreFailure_data()
    {
        nt::addRow("timeout", false);
        nt::addRow("refused-seek", true);
    }

    void endpointReturnDoesNotResumeAfterRestoreFailure()
    {
        const auto refuseSeek = nt::fetch<bool>();
        nt::TempDir dir;
        const std::string tone = dir.filePathString("endpoint-failure.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        const std::string endpoint = "muzaiten-test-sink";
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        const std::int64_t held = backend.m_resumePositionMs;
        // A preferred shared endpoint without fallback. The endpoint monitor never
        // runs here, so the endpoint counts as present until it is removed below.
        backend.m_sinkFactory = "pipewiresink";
        backend.m_profile.mode = "shared";
        backend.m_profile.sharedEndpoint = endpoint;
        backend.m_profile.sharedEndpointFallback = false;
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);

        // The release waits behind the armed restore, which keeps the wait and the resume intent.
        backend.handleEndpointRemoved(endpoint);
        NT_VERIFY(backend.m_waitingForOutput);
        NT_VERIFY(backend.m_resumeOnOutput);

        if (refuseSeek) {
            gst_element_set_state(backend.m_playbin, GST_STATE_NULL);
            GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                                GST_STATE_PAUSED,
                                                                GST_STATE_PLAYING,
                                                                GST_STATE_VOID_PENDING);
            backend.handleMessage(started);
            gst_message_unref(started);
        } else {
            backend.handleTargetTransitionTimeout();
        }
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(backend.m_resumePositionMs, held);
        NT_VERIFY(!backend.m_waitingForOutput);
        NT_VERIFY(!backend.m_resumeOnOutput);

        int stateEvents = 0;
        backend.stateChanged.connect([&stateEvents](PlaybackBackend::State) {
            ++stateEvents;
        });
        backend.handleEndpointAdded(endpoint);
        NT_WAIT(200);
        NT_COMPARE(stateEvents, 0);
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(backend.m_softPaused);
        NT_COMPARE(backend.m_targetState, PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_waitingForTargetState);
        GstState settled = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &settled, nullptr, 2 * GST_SECOND);
        NT_VERIFY(settled == GST_STATE_READY || settled == GST_STATE_NULL);

        // Only an explicit resume starts playback again, at the held position.
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 150, 3000);
        backend.stop();
    }

    // Control: the output leaves while a restore is armed, the restore completes with
    // the output still missing, and the output's return resumes the held stream.
    void endpointReturnStillResumesAfterArmedRestoreCompletes()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("endpoint-resume.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        const std::string endpoint = "muzaiten-test-sink";
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        backend.m_profile.mode = "shared";
        backend.m_profile.sharedEndpoint = endpoint;
        backend.m_profile.sharedEndpointFallback = false;
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);
        backend.handleEndpointRemoved(endpoint);

        // The real preroll and seek complete through the poll; the deferred release then holds the stream.
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.m_softPaused, 5000);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        NT_VERIFY(backend.m_waitingForOutput);
        NT_VERIFY(backend.m_resumeOnOutput);

        backend.handleEndpointAdded(endpoint);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_VERIFY(!backend.m_softPaused);
        backend.stop();
    }

    // A song that failed while its preferred output was there keeps its error when
    // that output leaves, and the output's return starts nothing.
    void failedSongStaysFailedWhenTheOutputLeaves()
    {
        nt::TempDir dir;
        const std::string broken = dir.filePathString("broken.flac");
        NT_VERIFY(nt::writeFile(broken, "invalid audio"));
        const std::string endpoint = "muzaiten-test-sink";
        GStreamerPlaybackBackend backend;
        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(fileUrlStd(broken));
        NT_TRY_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_WAIT(200); // Further reports about the same file arrive after the first.
        NT_COMPARE(errors.count(), std::size_t{1});
        const std::string message = backend.lastErrorMessage();
        NT_VERIFY(!message.empty());

        // The endpoint monitor never runs here, so the endpoint counts as present
        // until it is removed below.
        backend.m_sinkFactory = "pipewiresink";
        backend.m_profile.mode = "shared";
        backend.m_profile.sharedEndpoint = endpoint;
        backend.m_profile.sharedEndpointFallback = false;
        int stateEvents = 0;
        backend.stateChanged.connect([&stateEvents](PlaybackBackend::State) { ++stateEvents; });
        backend.handleEndpointRemoved(endpoint);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_waitingForOutput);
        backend.handleEndpointAdded(endpoint);
        NT_WAIT(200);
        NT_COMPARE(stateEvents, 0);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(backend.lastErrorMessage(), message);
        NT_COMPARE(errors.count(), std::size_t{1});
    }

    // A resume at position zero arms a preroll that holds no position. The deadline
    // abandons that preroll without a restore error, and the late preroll does not
    // request playback behind the observed state.
    void zeroPositionPrerollDeadlineIsNotARestoreFailure()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("zero-deadline.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.seek(0);
        NT_COMPARE(backend.m_resumePositionMs, std::int64_t{0});
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_VERIFY(!backend.m_nativePositionRestore);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{0});
        NT_VERIFY(backend.m_waitingForTargetState);

        // The preroll completes, so its ASYNC_DONE is on the bus when the deadline passes.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PAUSED);
        backend.handleTargetTransitionTimeout();

        NT_COMPARE(errors.count(), std::size_t{0});
        NT_VERIFY(backend.state() != PlaybackBackend::State::Error);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{-1});
        backend.pollBus();
        NT_COMPARE(errors.count(), std::size_t{0});
        NT_VERIFY(backend.state() != PlaybackBackend::State::Playing);
        backend.stop();
    }

    // A pipeline error during a zero-position preroll is an ordinary pipeline error,
    // and no held position exists, so the stream is not soft-paused for a resume. The
    // preroll's completion arriving after that error neither requests PLAYING nor
    // replaces the Error; only an explicit Play or Resume starts the track again.
    void zeroPositionPrerollErrorIsReportedAsItsPipelineError()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("zero-error.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.seek(0);
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{0});

        // The real preroll completes, so its ASYNC_DONE waits on the playbin bus.
        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 3 * GST_SECOND);
        NT_COMPARE(current, GST_STATE_PAUSED);

        // Declines the in-place recovery, so the error reaches the report.
        backend.m_lastRecoveryUri = backend.m_playingUri;
        backend.m_lastRecoveryPositionMs = backend.m_positionMs;
        GError *error = g_error_new_literal(GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "decode failure");
        GstMessage *message = gst_message_new_error(GST_OBJECT(backend.m_playbin), error, "probe");
        g_error_free(error);
        backend.handleMessage(message);
        gst_message_unref(message);

        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(std::get<0>(errors.first()), std::string("decode failure"));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_VERIFY(!backend.m_softPaused);
        NT_VERIFY(!backend.m_nativePositionRestore);

        // Draining the bus delivers the playbin ASYNC_DONE after the error. Nothing
        // may then move the pipeline to PLAYING.
        GstMessage *done = gst_message_new_async_done(GST_OBJECT(backend.m_playbin), GST_CLOCK_TIME_NONE);
        gst_element_post_message(backend.m_playbin, done);
        backend.pollBus();
        GstState pending = GST_STATE_VOID_PENDING;
        gst_element_get_state(backend.m_playbin, &current, &pending, 3 * GST_SECOND);
        NT_VERIFY2(current != GST_STATE_PLAYING && pending != GST_STATE_PLAYING,
                 "the abandoned zero-position preroll requested PLAYING after its error");

        // A later PLAYING transition report must not replace the terminal Error.
        GstMessage *started = gst_message_new_state_changed(GST_OBJECT(backend.m_playbin),
                                                            GST_STATE_PAUSED,
                                                            GST_STATE_PLAYING,
                                                            GST_STATE_VOID_PENDING);
        gst_element_post_message(backend.m_playbin, started);
        backend.pollBus();
        NT_COMPARE(errors.count(), std::size_t{1});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(backend.m_targetState, PlaybackBackend::State::Error);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{-1});

        // An explicit Play starts the track from its beginning, without another error.
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_COMPARE(errors.count(), std::size_t{1});
        backend.stop();
    }

    // A restore armed at a positive position and retargeted to zero still seeks to
    // zero: the retarget is the newest owed position, and the restore completes only
    // after that seek is accepted and flushed.
    void nativeRestoreRetargetedToZeroSeeksToZero()
    {
        nt::TempDir dir;
        const std::string tone = dir.filePathString("retarget-zero.wav");
        NT_VERIFY(writeToneWav(tone, 440.0, 30'000));
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);
        backend.play(fileUrlStd(tone));
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() >= 400, 3000);
        backend.pause();
        backend.m_sinkFactory = "pipewiresink";
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_VERIFY(backend.m_nativePositionRestore);
        backend.seek(0);
        NT_COMPARE(backend.m_pendingSeekMs, std::int64_t{0});

        NT_TRY_VERIFY_WITH_TIMEOUT(!backend.m_nativePositionRestore, 5000);
        NT_COMPARE(backend.m_lastSeekMs, std::int64_t{0});
        NT_COMPARE(errors.count(), std::size_t{0});
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
        NT_VERIFY(backend.position() < 1000);
        backend.stop();
    }

    // What the native PipeWire transport is given, checked without needing
    // its plugin: the endpoint goes in target-object and endpoints come from
    // PipeWire's own device provider. Auto never claims a missing plugin.
    void transportsNameEndpointsTheirOwnWay()
    {
        NT_COMPARE(std::string(GStreamerPlaybackBackend::streamTargetProperty("pipewiresink")),
                 std::string("target-object"));
        NT_COMPARE(std::string(GStreamerPlaybackBackend::streamTargetProperty("pulsesink")),
                 std::string("device"));
        NT_VERIFY(GStreamerPlaybackBackend::streamTargetProperty("alsasink") == nullptr);
        NT_COMPARE(OutputEndpointMonitor::providerFor("pipewiresink"),
                 std::string("pipewiredeviceprovider"));
        NT_COMPARE(OutputEndpointMonitor::providerFor("pulsesink"),
                 std::string("pulsedeviceprovider"));
        NT_VERIFY(OutputEndpointMonitor::providerFor("alsasink").empty());

        gst_init(nullptr, nullptr);
        GstElementFactory *native = gst_element_factory_find("pipewiresink");
        const std::string autoFactory = GStreamerPlaybackBackend::sharedSinkFactory("auto");
        if (native != nullptr) {
            gst_object_unref(native);
            NT_COMPARE(autoFactory, std::string("pipewiresink"));
        } else {
            NT_VERIFY(GStreamerPlaybackBackend::sharedSinkFactory("pipewire").empty());
            NT_VERIFY(autoFactory != "pipewiresink");
        }
    }

    void outputStatusIsHonestAboutDestinations()
    {
        // The silent test sink cannot route to an endpoint: a configured one
        // is reported as unsupported, never as honored.
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        backend.setProfile(profile);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::System);
        NT_COMPARE(backend.outputStatus().transport, std::string("silent"));
        profile.sharedEndpoint = "some_sink";
        profile.sharedEndpointLabel = "Some sink";
        backend.setProfile(profile);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Unsupported);
        NT_COMPARE(backend.outputStatus().preferredLabel, std::string("Some sink"));
    }

    // A direct open asks which card is selected right now and waits while
    // it is absent, resuming only the intent the user left it with.
    void directOpenWaitsForItsCard()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string path = dir.filePathString("direct.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 5000));

        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = "bit-perfect";
        profile.sink = "alsa";
        profile.device = "hw:2";
        profile.deviceId = "alsa_card.a";
        backend.setProfile(profile);
        bool present = false;
        int checks = 0;
        backend.setDirectDeviceCheck([&](const std::string &stableId, const std::string &) {
            if (stableId != "alsa_card.a") {
                return PlaybackBackend::DirectDevice{};
            }
            ++checks;
            PlaybackBackend::DirectDevice device;
            device.available = present;
            device.hwPath = present ? "hw:3" : std::string();
            device.label = "Card A";
            return device;
        });

        backend.play(fileUrlStd(path));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        NT_COMPARE(backend.outputStatus().preferredLabel, std::string("Card A"));
        backend.retryDirectDevice();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);

        present = true;
        backend.retryDirectDevice();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 5000);
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Direct);

        // Bit-perfect pauses release the card, so a resume checks it again.
        backend.pause();
        present = false;
        const int before = checks;
        backend.resume();
        NT_VERIFY(checks > before);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        backend.pause();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        present = true;
        backend.retryDirectDevice();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 5000);
        backend.stop();
    }

    void missingDirectSinkNeverPlaysElsewhere()
    {
        nt::TempDir dir;
        const auto path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 10000));
        GStreamerPlaybackBackend backend;
        ::unsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
        auto *registry = gst_registry_get();
        auto *removed = gst_registry_lookup_feature(registry, "alsasink");
        if (removed != nullptr) gst_registry_remove_feature(registry, removed);
        const auto restore = muzaiten::native::makeScopeGuard([&] {
            ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
            if (removed != nullptr) {
                gst_registry_add_feature(registry, removed);
                gst_object_unref(removed);
            }
        });
        nt::SignalSpy errors(backend.errorOccurred);
        PlaybackProfile direct;
        direct.mode = "bit-perfect";
        direct.device = "hw:7";
        backend.setProfile(direct);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(errors.count(), std::size_t{1});

        backend.play(fileUrlStd(path));
        nt::wait(500);
        NT_COMPARE(backend.position(), std::int64_t{0});
        NT_COMPARE(backend.state(), PlaybackBackend::State::Error);
        NT_COMPARE(errors.count(), std::size_t{2});
        NT_COMPARE(backend.lastErrorMessage(), std::string("No usable GStreamer audio sink is available"));

        // The next output that exists plays again.
        ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
        backend.setProfile(PlaybackProfile{});
        backend.play(fileUrlStd(path));
        NT_TRY_VERIFY(backend.position() > 200);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Playing);
    }

    void exclusiveSourceReplacement_data()
    {
        nt::addRow("direct", false, true);
        nt::addRow("native", true, true);
        nt::addRow("missing", true, false);
    }

    void exclusiveSourceReplacement()
    {
        const auto [native, available] = nt::fetch<bool, bool>();
        nt::TempDir dir;
        const auto path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440, 8000));
        const auto url = fileUrlStd(path);
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = "bit-perfect";
        backend.setProfile(profile);
        backend.play(url);
        NT_TRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
        if (native) {
            backend.setOutputMode(PlaybackBackend::OutputMode::NativeDsd);
            backend.setDirectDeviceCheck([available](const std::string &, const std::string &) {
                PlaybackBackend::DirectDevice device;
                device.available = available;
                return device;
            });
        }
        ElapsedTimer timer;
        timer.start();
        if (native) backend.loadPaused(fileUrlStd(dir.filePathString("missing.dsf")));
        else backend.play(url);
        NT_VERIFY2(timer.elapsed() < 700, "source replacement blocked the runtime thread");
        if (!native) {
            NT_TRY_COMPARE(backend.state(), PlaybackBackend::State::Playing);
            NT_TRY_VERIFY(backend.position() > 0);
        } else if (available) {
            NT_TRY_COMPARE(backend.state(), PlaybackBackend::State::Error);
        } else {
            NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
            NT_TRY_COMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        }
    }

    void nativeDsdStartWaitsForItsCard()
    {
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.deviceId = "alsa_card.a";
        backend.setProfile(profile);
        backend.setDirectDeviceCheck([](const std::string &, const std::string &) {
            return PlaybackBackend::DirectDevice{};
        });
        backend.setOutputMode(PlaybackBackend::OutputMode::NativeDsd, "hw:2");
        backend.play(fileUrlStd(std::string("/nonexistent/track.dsf")));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        NT_VERIFY(backend.hasSource());
        NT_COMPARE(backend.outputStatus().route, OutputStatus::Route::Waiting);
        backend.resume();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        backend.stop();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(!backend.hasSource());
    }

    void exclusivePauseClosesTheDevice_data()
    {
        nt::addRow("bit-perfect", false);
        nt::addRow("native-dsd", true);
    }

    // ALSA's null device opens and closes like a card without being one. It
    // takes audio as fast as it comes, so the song is loaded paused.
    void exclusivePauseClosesTheDevice()
    {
        const auto dsd = nt::fetch<bool>();
        nt::TempDir dir;
        const auto path = dir.filePathString(dsd ? "tone.dsf" : "tone.wav");
        NT_VERIFY(dsd ? writeSilentDsf(path, 10) : writeToneWav(path, 440.0, 10'000));
        ::unsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
        const auto restore = muzaiten::native::makeScopeGuard([] {
            ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
        });
        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = "bit-perfect";
        profile.device = "null";
        backend.setProfile(profile);
        if (dsd) {
            if (!backend.dsdSupport().nativePassthrough) NT_SKIP("no native DSD plugins");
            backend.setOutputMode(PlaybackBackend::OutputMode::NativeDsd, "null");
        }
        const auto deviceOpen = [&backend] {
            auto *ring = GST_AUDIO_BASE_SINK(backend.m_audioSink)->ringbuffer;
            return ring != nullptr && gst_audio_ring_buffer_device_is_open(ring);
        };
        backend.loadPaused(fileUrlStd(path));
        NT_COMPARE(backend.m_dsdActive, dsd);
        NT_TRY_VERIFY(backend.state() == PlaybackBackend::State::Paused && !backend.m_waitingForTargetState);
        NT_VERIFY(deviceOpen());
        backend.seek(4'000);
        NT_TRY_VERIFY(backend.position() == 4'000 && !backend.m_seekInFlight);

        backend.pause();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        NT_VERIFY(!deviceOpen());
        const auto held = backend.resumePosition();
        NT_VERIFY(std::abs(held - 4'000) < 100);

        nt::SignalSpy finished(backend.finished);
        nt::SignalSpy errors(backend.errorOccurred);
        backend.resume();
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_COMPARE(errors.count(), std::size_t{0});
        NT_VERIFY(backend.position() >= held);
        backend.stop();
    }

    void shortSuccessorCannotCancelPendingHandoff()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string firstPath = dir.filePathString("short-one.wav");
        const std::string secondPath = dir.filePathString("short-two.wav");
        NT_VERIFY(writeToneWav(firstPath, 440.0, 1200));
        NT_VERIFY(writeToneWav(secondPath, 660.0, 1200));

        GStreamerPlaybackBackend backend;
        nt::SignalSpy advanced(backend.preparedTrackStarted);
        nt::SignalSpy finished(backend.finished);
        nt::SignalSpy errors(backend.errorOccurred);
        ElapsedTimer elapsed;
        std::int64_t advanceAtMs = -1;
        std::int64_t positionAtAdvance = -1;
        backend.preparedTrackStarted.connect([&]() {
            advanceAtMs = elapsed.elapsed();
            positionAtAdvance = backend.position();
        });
        elapsed.start();
        backend.play(fileUrlStd(firstPath));
        backend.prepareNext(fileUrlStd(secondPath));

        NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 5000);
        NT_VERIFY2(advanceAtMs >= 800,
                 ("handoff committed " + std::to_string(advanceAtMs) + " ms after play, before the successor was audible").c_str());
        NT_COMPARE(positionAtAdvance, std::int64_t{0});
        NT_TRY_COMPARE_WITH_TIMEOUT(finished.count(), std::size_t{1}, 5000);
        NT_COMPARE(errors.count(), std::size_t{0});
    }

    void brokenPreparedServiceSongLetsTheCurrentOneFinish()
    {
        nt::TempDir dir;
        const auto path = dir.filePathString("song.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 3000));
        const auto audio = nt::readFile(path);
        NT_VERIFY(audio);
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const bool prepared = socket->readAll().find("/prepared") != std::string::npos;
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + std::to_string(audio->size()) + "\r\nConnection: close\r\n\r\n"
                              + (prepared ? audio->substr(0, 24044) : *audio));
                if (!prepared) socket->disconnectFromHost();
            });
        });
        const auto base = "http://127.0.0.1:" + std::to_string(server.serverPort());
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        backend.setSourceIdentity(MediaRef{"example.native", "current"}.toUri(), base + "/current");
        nt::SignalSpy errors(backend.errorOccurred);
        nt::SignalSpy finished(backend.finished);
        std::int64_t furthestMs = 0;
        backend.positionChanged.connect([&](std::int64_t ms) { furthestMs = std::max(furthestMs, ms); });
        backend.play(base + "/current");
        NT_TRY_VERIFY(backend.position() > 0);

        PlaybackBackend::ServiceStreamInfo info;
        info.openingKey = "prepared";
        info.deliveryKind = "loopback-gateway";
        info.representation.mode = StreamRepresentation::Mode::Sequential;
        backend.prepareServiceOpening(base + "/prepared", info, true);
        NT_TRY_VERIFY(backend.preparedServiceOpeningUsable(base + "/prepared", "prepared"));
        const auto prepared = backend.m_preparedSession;
        NT_VERIFY(backend.armServiceHandoff(1, PlaybackTiming::request()));
        prepared->failSession(false, "Stream playback failed");

        NT_TRY_COMPARE(finished.size(), std::size_t{1});
        NT_VERIFY(errors.empty());
        NT_VERIFY2(furthestMs >= 2500, std::to_string(furthestMs).c_str());
        NT_COMPARE(backend.state(), PlaybackBackend::State::Stopped);
    }

    void lateStopSuppressionCancelsConsumedSuccessor()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string firstPath = dir.filePathString("late-one.wav");
        const std::string secondPath = dir.filePathString("late-two.wav");
        NT_VERIFY(writeToneWav(firstPath, 440.0, 1800));
        NT_VERIFY(writeToneWav(secondPath, 660.0, 5000));

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        Track first;
        first.path = firstPath;
        player.resetQueue({first});
        nt::SignalSpy errors(backend->errorOccurred);
        bool suppressionArmed = false;
        backend->aboutToNeedNext.connect([&]() {
            if (!suppressionArmed) {
                suppressionArmed = true;
                backend->stabilizeGaplessHandoff();
                backend->setGaplessStopPending(true);
            }
        });
        std::vector<std::string> finishedTracks;
        player.trackFinished.connect([&](const Track &track) { finishedTracks.push_back(track.path); });

        player.playAt(0);
        backend->prepareNext(fileUrlStd(secondPath));

        NT_TRY_VERIFY_WITH_TIMEOUT(suppressionArmed, 5000);
        NT_TRY_VERIFY_WITH_TIMEOUT(!finishedTracks.empty(), 8000);
        NT_COMPARE(finishedTracks, std::vector<std::string>{firstPath});
        NT_COMPARE(player.currentTrack().path, firstPath);
        NT_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(errors.count(), std::size_t{0});
    }

    // Repeat All has queued the first song for the end of the last one. A song
    // added then comes next, and the player names what is heard.
    void aSongAddedBeforeTheWrapIsTheOneThatPlays()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        std::vector<Track> tracks;
        for (const auto &[name, frequency] : {std::pair{"wrap-a.wav", 440.0}, {"wrap-b.wav", 660.0}, {"wrap-c.wav", 880.0}}) {
            Track track;
            track.path = dir.filePathString(name);
            NT_VERIFY(writeToneWav(track.path, frequency, 2500));
            tracks.push_back(track);
        }

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue({tracks[0], tracks[1]});
        player.setRepeatMode(RepeatMode::All);
        nt::SignalSpy errors(backend->errorOccurred);
        const auto claimed = [&] {
            std::scoped_lock lock(backend->m_mutex);
            return backend->m_gaplessAdvancePending && backend->m_currentUri == fileUrlStd(tracks[0].path);
        };
        std::vector<std::pair<std::string, std::string>> started;
        player.currentTrackChanged.connect([&](const Track &track, bool) {
            std::scoped_lock lock(backend->m_mutex);
            started.emplace_back(fileUrlStd(track.path), backend->m_playingUri);
        });

        player.playAt(1);
        started.clear();
        NT_TRY_VERIFY_WITH_TIMEOUT(claimed(), 8000);
        player.appendTracks({tracks[2]});
        NT_TRY_VERIFY_WITH_TIMEOUT(!started.empty(), 8000);
        NT_COMPARE(started.front().first, fileUrlStd(tracks[2].path));
        NT_COMPARE(started.front().second, fileUrlStd(tracks[2].path));
        NT_COMPARE(errors.count(), std::size_t{0});
    }

    void gaplessHandoffsCommitEverySuccessorAtZero()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());

        std::vector<std::string> urls;
        for (const auto &[name, frequency, durationMs] : {
                 std::tuple{std::string("one.wav"), 440.0, 1000},
                 std::tuple{std::string("two.wav"), 660.0, 2200},
                 std::tuple{std::string("three.wav"), 880.0, 400},
            }) {
            const std::string path = dir.filePathString(name);
            NT_VERIFY(writeToneWav(path, frequency, durationMs));
            urls.push_back(fileUrlStd(path));
        }

        GStreamerPlaybackBackend backend;
        nt::SignalSpy errors(backend.errorOccurred);
        nt::SignalSpy finished(backend.finished);
        std::vector<std::int64_t> positionsAtAdvance;
        int current = 0;
        backend.preparedTrackStarted.connect([&]() {
            ++current;
            positionsAtAdvance.push_back(backend.position());
            if (static_cast<std::size_t>(current + 1) < urls.size()) {
                backend.prepareNext(urls.at(static_cast<std::size_t>(current + 1)));
            } else {
                backend.prepareNext({});
            }
        });

        backend.play(urls.at(0));
        backend.prepareNext(urls.at(1));

        NT_TRY_COMPARE_WITH_TIMEOUT(current, 2, 8000);
        NT_TRY_COMPARE_WITH_TIMEOUT(finished.count(), std::size_t{1}, 8000);
        NT_COMPARE(errors.count(), std::size_t{0});
        NT_COMPARE(positionsAtAdvance, std::vector<std::int64_t>({0, 0}));
        NT_COMPARE(backend.state(), PlaybackBackend::State::Stopped);
    }

    // A fingerprint covers the opening as it is heard once. Going back to the
    // beginning would put the first seconds in twice.
    void startingASongOverDropsItsFingerprint()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 6000));
        GStreamerPlaybackBackend backend;
        backend.setPlaybackFingerprintTarget("ext://example.fingerprint/one");
        backend.play(fileUrlStd(path));
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 500, 5000);
        NT_VERIFY(backend.m_fpArmed.load());
        backend.seek(0);
        NT_VERIFY(!backend.m_fpArmed.load());
        NT_VERIFY(backend.m_fpTargetUri.empty());
        backend.stop();

        // Nothing was heard yet, so the capture has a clean beginning.
        backend.setPlaybackFingerprintTarget("ext://example.fingerprint/two");
        backend.seek(0);
        NT_VERIFY(backend.m_fpArmed.load());
    }

    // A short song is read to its end before it is heard, so its own
    // about-to-finish comes before its first sound and nothing follows it. Its
    // length must still replace the one before.
    void shortGaplessSongsReportTheirOwnLength()
    {
        nt::TempDir dir;
        const std::vector<int> lengths{2500, 1000, 1200, 3000};
        std::vector<Track> tracks;
        for (const int length : lengths) {
            Track track;
            track.path = dir.filePathString(std::to_string(length) + ".wav");
            NT_VERIFY(writeToneWav(track.path, 440.0, length));
            tracks.push_back(track);
        }
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue(tracks);
        std::vector<int> heard;
        std::vector<std::string> wrong;
        backend->positionChanged.connect([&](std::int64_t position) {
            // Leave a few polls for the length to arrive.
            if (position < 500) return;
            const int length = lengths.at(static_cast<std::size_t>(player.queueIndex()));
            if (heard.empty() || heard.back() != length) heard.push_back(length);
            if (backend->duration() != length) {
                wrong.push_back(std::to_string(length) + " ms song at " + std::to_string(position)
                                + " ms reported " + std::to_string(backend->duration()) + " ms");
            }
        });
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(player.queueIndex() == 3 && backend->state() == PlaybackBackend::State::Stopped,
                                   15000);
        NT_COMPARE(heard, lengths);
        NT_VERIFY2(wrong.empty(), wrong.empty() ? "" : wrong.front().c_str());
    }

    // A song read to its end with nothing queued behind it leaves the boundary
    // closed. A length that was unknown when it reached the sink must still arrive.
    void lengthMissedAtAHandoffIsLearnedLater()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 1000));
        GStreamerPlaybackBackend backend;
        nt::SignalSpy readToItsEnd(backend.aboutToNeedNext);
        backend.play(fileUrlStd(path));
        NT_TRY_VERIFY_WITH_TIMEOUT(readToItsEnd.count() > 0 && backend.state() == PlaybackBackend::State::Playing,
                                   3000);
        backend.m_durationMs = 0;
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.duration(), std::int64_t{1000}, 700);
    }

    void pipelineRebuildInvalidatesArmedHandoff()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string firstPath = dir.filePathString("rebuild-one.wav");
        const std::string secondPath = dir.filePathString("rebuild-two.wav");
        NT_VERIFY(writeToneWav(firstPath, 440.0, 1200));
        NT_VERIFY(writeToneWav(secondPath, 660.0, 1200));

        GStreamerPlaybackBackend backend;
        nt::SignalSpy needNext(backend.aboutToNeedNext);
        nt::SignalSpy advanced(backend.preparedTrackStarted);
        backend.play(fileUrlStd(firstPath));
        backend.prepareNext(fileUrlStd(secondPath));
        NT_TRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > 0, 1000);

        PlaybackProfile changed;
        changed.softwareVolume = false;
        backend.setProfile(changed);
        NT_VERIFY(!backend.hasSource());
        NT_COMPARE(backend.position(), std::int64_t{0});
        NT_WAIT(1500);
        NT_COMPARE(advanced.count(), std::size_t{0});
    }

    void pauseDuringArmedHandoffResumesTheAudibleTrack()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string firstPath = dir.filePathString("pause-one.wav");
        const std::string secondPath = dir.filePathString("pause-two.wav");
        NT_VERIFY(writeToneWav(firstPath, 440.0, 2500));
        NT_VERIFY(writeToneWav(secondPath, 660.0, 1000));

        GStreamerPlaybackBackend backend;
        nt::SignalSpy needNext(backend.aboutToNeedNext);
        nt::SignalSpy advanced(backend.preparedTrackStarted);
        std::int64_t positionAtAdvance = -1;
        backend.preparedTrackStarted.connect([&]() {
            positionAtAdvance = backend.position();
        });
        backend.play(fileUrlStd(firstPath));
        backend.prepareNext(fileUrlStd(secondPath));
        NT_TRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);

        backend.pause();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        NT_WAIT(2800);
        NT_COMPARE(advanced.count(), std::size_t{0});

        backend.resume();
        NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 5000);
        NT_COMPARE(positionAtAdvance, std::int64_t{0});
    }

    void cancelledHandoffErrorCannotRestartPreroll_data()
    {
        nt::addRow("during-release", true, false);
        nt::addRow("after-release", true, true);
        nt::addRow("keep-open", false, false);
    }

    void cancelledHandoffErrorCannotRestartPreroll()
    {
        const auto [releaseOutput, delayed] = nt::fetch<bool, bool>();
        nt::TempDir dir;
        const auto first = dir.filePathString("outgoing.wav");
        const auto second = dir.filePathString("successor.wav");
        NT_VERIFY(writeToneWav(first, 440.0, 2500));
        NT_VERIFY(writeToneWav(second, 660.0, 1000));

        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.releaseSinkOnPause = releaseOutput;
        backend.setProfile(profile);
        nt::SignalSpy needNext(backend.aboutToNeedNext);
        nt::SignalSpy errors(backend.errorOccurred);
        std::vector<std::int64_t> advances;
        backend.preparedTrackStarted.connect([&] { advances.push_back(backend.position()); });
        backend.play(fileUrlStd(first));
        backend.prepareNext(fileUrlStd(second));
        NT_TRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);

        // Deliver the cancelled successor's error immediately before the
        // pipeline's READY message or while the output is already released.
        struct Release {
            GstElement *pipeline;
            bool delayed;
            std::atomic<bool> posted{false};

            bool postError(GstBus *bus) const
            {
                auto *error = g_error_new_literal(GST_STREAM_ERROR, GST_STREAM_ERROR_FAILED, "stream unlinked");
                auto *message = gst_message_new_error(GST_OBJECT(pipeline), error, nullptr);
                g_error_free(error);
                return gst_bus_post(bus, message);
            }
        } injection{backend.m_playbin, delayed};
        GstBus *pipelineBus = gst_element_get_bus(injection.pipeline);
        const auto handler = g_signal_connect(pipelineBus, "sync-message::state-changed",
            G_CALLBACK(+[](GstBus *bus, GstMessage *message, gpointer data) {
                auto &release = *static_cast<Release *>(data);
                if (release.delayed || GST_MESSAGE_SRC(message) != GST_OBJECT(release.pipeline)) return;
                GstState next;
                gst_message_parse_state_changed(message, nullptr, &next, nullptr);
                if (next == GST_STATE_READY) release.posted = release.postError(bus);
            }), &injection);
        backend.pause();
        g_signal_handler_disconnect(pipelineBus, handler);
        if (injection.delayed) injection.postError(pipelineBus);
        gst_object_unref(pipelineBus);
        NT_VERIFY(injection.delayed || injection.posted.load());
        backend.pollBus();
        NT_VERIFY(backend.m_lastRecoveryUri.empty());
        // With the output open, PAUSED can precede completion of the restore seek.
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Paused
                                   && backend.m_pendingSeekMs < 0 && !backend.m_seekInFlight, 3000);

        GstState current = GST_STATE_NULL;
        GstState pending = GST_STATE_VOID_PENDING;
        gst_element_get_state(backend.m_playbin, &current, &pending, 0);
        NT_COMPARE(current, releaseOutput ? GST_STATE_READY : GST_STATE_PAUSED);
        NT_COMPARE(pending, GST_STATE_VOID_PENDING);
        NT_VERIFY(advances.empty());
        const auto held = backend.resumePosition();
        NT_VERIFY(held > 0);

        backend.resume();
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 150, 3000);
        NT_TRY_COMPARE_WITH_TIMEOUT(advances.size(), std::size_t{1}, 5000);
        NT_COMPARE(advances.front(), std::int64_t{0});
        NT_COMPARE(backend.m_playingUri, fileUrlStd(second));
        NT_COMPARE(errors.count(), std::size_t{0});
    }

    // playbin can refuse the way down while it sets up the successor, and then
    // goes on playing. The refusal is rare, so the test causes it once.
    void pauseStopsAPipelineThatRefusesReady()
    {
        nt::TempDir dir;
        const auto first = dir.filePathString("outgoing.wav");
        const auto second = dir.filePathString("successor.wav");
        NT_VERIFY(writeToneWav(first, 440.0, 2500));
        NT_VERIFY(writeToneWav(second, 660.0, 1000));
        GStreamerPlaybackBackend backend;
        nt::SignalSpy needNext(backend.aboutToNeedNext);
        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(fileUrlStd(first));
        backend.prepareNext(fileUrlStd(second));
        NT_TRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);
        NT_VERIFY(backend.m_gaplessAdvancePending);

        using ChangeState = GstStateChangeReturn (*)(GstElement *, GstStateChange);
        static ChangeState original;
        static bool refused;
        refused = false;
        GstElementClass *const type = GST_ELEMENT_GET_CLASS(backend.m_playbin);
        original = type->change_state;
        type->change_state = [](GstElement *element, GstStateChange change) {
            if (change == GST_STATE_CHANGE_PLAYING_TO_PAUSED && !std::exchange(refused, true))
                return GST_STATE_CHANGE_FAILURE;
            return original(element, change);
        };
        backend.pause();
        type->change_state = original;
        NT_VERIFY(refused);

        GstState current = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, nullptr, 0);
        NT_COMPARE(current, GST_STATE_READY);
        NT_COMPARE(backend.state(), PlaybackBackend::State::Paused);
        const auto held = backend.resumePosition();
        NT_VERIFY(held > 0);

        backend.resume();
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.position() > held + 150, 3000);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    void playerCorePresentsEveryTrackOnceInAudibleOrder()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());

        std::vector<Track> tracks;
        // Keep the middle tone above GStreamer playbin's ~2 s decode buffer so
        // its about-to-finish handoff fires after it becomes audible, while
        // keeping the opening and closing tones short.
        for (const auto &[name, frequency, durationMs] : {
                 std::tuple{std::string("queue-one.wav"), 440.0, 300},
                 std::tuple{std::string("queue-two.wav"), 660.0, 2200},
                 std::tuple{std::string("queue-three.wav"), 880.0, 300},
             }) {
            Track track;
            const std::string pathQ = dir.filePathString(name);
            track.path = pathQ;
            track.title = name;
            NT_VERIFY(writeToneWav(pathQ, frequency, durationMs));
            tracks.push_back(track);
        }

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue(tracks);
        std::vector<std::string> presented;
        std::vector<std::int64_t> positionsAtPresentation;
        std::vector<std::string> finished;
        player.currentTrackChanged.connect([&](const Track &track, bool) {
                    presented.push_back(track.path);
                    positionsAtPresentation.push_back(backend->position());
                });
        player.trackFinished.connect([&](const Track &track) { finished.push_back(track.path); });

        player.playAt(0);

        NT_TRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 2, 8000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
        NT_COMPARE(presented, (std::vector<std::string>{tracks.at(0).path, tracks.at(1).path, tracks.at(2).path}));
        NT_COMPARE(positionsAtPresentation, std::vector<std::int64_t>({0, 0, 0}));
        NT_COMPARE(finished, (std::vector<std::string>{tracks.at(0).path, tracks.at(1).path, tracks.at(2).path}));
    }

    void songsDamagedInTheMiddleDoNotAddUp()
    {
        nt::TempDir dir;
        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        const std::string whole = dir.filePathString("whole.flac");
        const std::string description = "audiotestsrc num-buffers=60 ! flacenc ! filesink location=" + whole;
        GstElement *writer = gst_parse_launch(description.c_str(), nullptr);
        NT_VERIFY(writer != nullptr);
        gst_element_set_state(writer, GST_STATE_PLAYING);
        GstBus *bus = gst_element_get_bus(writer);
        GstMessage *end = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND,
            static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        if (end != nullptr) gst_message_unref(end);
        gst_object_unref(bus);
        gst_element_set_state(writer, GST_STATE_NULL);
        gst_object_unref(writer);
        std::ifstream in(whole, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(in)), {});
        NT_VERIFY(bytes.size() > 8192);
        for (std::size_t i = bytes.size() / 2; i < bytes.size(); ++i) bytes[i] = static_cast<char>(i * 37 % 251);
        std::vector<Track> tracks;
        for (int i = 0; i < 7; ++i) {
            Track track;
            track.path = dir.filePathString("half" + std::to_string(i) + ".flac");
            NT_VERIFY(nt::writeFile(track.path, bytes));
            tracks.push_back(track);
        }
        Track last;
        last.path = dir.filePathString("last.wav");
        NT_VERIFY(writeToneWav(last.path, 440.0, 300));
        tracks.push_back(last);
        player.resetQueue(tracks);
        player.playAt(0);
        NT_TRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 7, 20000);
    }

    void damagedSongsDoNotEndPlayback()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        std::vector<Track> tracks;
        const auto add = [&](const std::string &name, int durationMs) {
            Track track;
            track.path = dir.filePathString(name);
            track.title = name;
            const bool ok = durationMs > 0 ? writeToneWav(track.path, 440.0, durationMs)
                                           : nt::writeFile(track.path, std::string(4096, 'x'));
            tracks.push_back(track);
            return ok;
        };
        NT_VERIFY(add("opening.wav", 1500));
        NT_VERIFY(add("noise.flac", 0));
        NT_VERIFY(add("empty-inside.mp3", 0));
        NT_VERIFY(add("closing.wav", 600));

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue(tracks);
        std::vector<std::string> finished, skipped;
        player.trackFinished.connect([&](const Track &track) { finished.push_back(track.title); });
        player.trackStartSkipped.connect([&](const Track &track, const std::string &, const std::string &) {
            skipped.push_back(track.title);
        });
        player.playAt(0);
        NT_TRY_COMPARE_WITH_TIMEOUT(player.queueIndex(), 3, 12000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
        // The song before a damaged one ends by itself, and each notice names
        // the file that is damaged.
        NT_COMPARE(finished, (std::vector<std::string>{"opening.wav", "closing.wav"}));
        NT_COMPARE(skipped, (std::vector<std::string>{"noise.flac", "empty-inside.mp3"}));
    }

    void playNextDuringArmedHandoffChangesTheAudibleSuccessor()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());

        const auto makeTrack = [&](const std::string &name, double frequency, int durationMs) {
            Track track;
            const std::string pathQ = dir.filePathString(name);
            track.path = pathQ;
            track.title = name;
            if (!writeToneWav(pathQ, frequency, durationMs)) {
                track.path.clear();
            }
            return track;
        };
        const Track first = makeTrack(std::string("mutate-one.wav"), 440.0, 2500);
        const Track originalNext = makeTrack(std::string("mutate-two.wav"), 660.0, 2200);
        const Track last = makeTrack(std::string("mutate-three.wav"), 880.0, 500);
        const Track playNext = makeTrack(std::string("mutate-inserted.wav"), 550.0, 2200);
        NT_VERIFY(!first.path.empty());
        NT_VERIFY(!originalNext.path.empty());
        NT_VERIFY(!last.path.empty());
        NT_VERIFY(!playNext.path.empty());

        auto *backend = new GStreamerPlaybackBackend;
        PlayerCore player(backend);
        player.resetQueue({first, originalNext, last});
        nt::SignalSpy needNext(backend->aboutToNeedNext);
        std::vector<std::string> presented;
        player.currentTrackChanged.connect([&](const Track &track, bool) { presented.push_back(track.path); });
        player.playAt(0);
        NT_TRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1, 3000);

        player.playTracksNext({playNext});

        NT_TRY_COMPARE_WITH_TIMEOUT(presented.size(), std::size_t{4}, 14000);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
        NT_COMPARE(presented,
                 (std::vector<std::string>{first.path, playNext.path, originalNext.path, last.path}));
    }

    void hostStreamFetcherContract()
    {
        const nt::ScopedEnv envFetcher("MUZAITEN_STREAM_FETCHER", "host");
        const bool previousCollecting = PlaybackTiming::collecting;
        PlaybackTiming::collecting = true;
        const auto restoreCollecting = nt::makeScopeGuard([previousCollecting] {
            PlaybackTiming::collecting = previousCollecting;
        });

        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string shortPath = dir.filePathString("short.wav");
        const std::string longPath = dir.filePathString("long.wav");
        NT_VERIFY(writeToneWav(shortPath, 440.0, 1000));
        NT_VERIFY(writeToneWav(longPath, 550.0, 20000));
        const auto shortWavOpt = nt::readFile(shortPath);
        const auto longWavOpt = nt::readFile(longPath);
        NT_VERIFY(shortWavOpt.has_value() && longWavOpt.has_value());
        const std::string shortWav = *shortWavOpt;
        const std::string longWav = *longWavOpt;

        // 1. Basic host-fetcher playback and timing stages.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(shortWav.size()) + "\r\nConnection: close\r\n\r\n" + shortWav);
                    socket->disconnectFromHost();
                });
            });

            GStreamerPlaybackBackend backend;
            backend.setServiceSourceCheck([](const std::string &) { return true; });
            const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/short";
            const auto attempt = PlaybackTiming::request();
            backend.setTimingAttempt(attempt);
            backend.setSourceIdentity(MediaRef{"example.host", "short"}.toUri(), url);
            nt::SignalSpy finished(backend.finished);
            backend.play(url);
            NT_TRY_COMPARE_WITH_TIMEOUT(finished.size(), std::size_t{1}, 5000);

            NT_VERIFY(hasOkStage(attempt, "fetcher-open"));
            NT_VERIFY(hasOkStage(attempt, "source-headers"));
            NT_VERIFY(hasOkStage(attempt, "fetcher-first-byte"));
            NT_VERIFY(hasOkStage(attempt, "source-first-buffer"));
            NT_VERIFY(hasOkStage(attempt, "fetcher-low-watermark"));
            NT_VERIFY(hasOkStage(attempt, "preroll"));
            NT_VERIFY(hasOkStage(attempt, "first-audio-rendered"));
        }

        // 2. Sequential handle: seek beyond buffer never sends Range and re-resolves.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            std::vector<std::string> requests;
            std::vector<nt::TestSocket *> heldSockets;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    requests.push_back(req);
                    if (req.find("/seq-1") != std::string::npos) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + std::to_string(longWav.size()) + "\r\nConnection: close\r\n\r\n"
                                      + longWav.substr(0, 24044));
                        socket->flush();
                        heldSockets.push_back(socket);
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                      + std::to_string(longWav.size()) + "\r\nConnection: close\r\n\r\n"
                                      + longWav);
                        socket->disconnectFromHost();
                    }
                });
            });

            struct SeqResolver final : MediaResolver {
                std::uint16_t port = 0;
                int resolutions = 0;
                std::vector<std::string> releasedLeases;
                Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
                {
                    const auto id = static_cast<Async::RequestId>(++resolutions);
                    PlayableSource source;
                    source.url = "http://127.0.0.1:" + std::to_string(port) + "/"
                                 + (purpose == ResolvePurpose::Revalidate ? "seq-2" : "seq-1");
                    source.deliveryKind = "loopback-gateway";
                    source.extensionId = "example.seq";
                    source.expiresAtMs = nowEpochMs() + 60000;
                    source.representation.mode = StreamRepresentation::Mode::Sequential;
                    source.lease = {source.extensionId, "lease-" + std::to_string(id),
                                    track.queueOccurrenceId, {}, 0, 1, source.expiresAtMs};
                    done({id, 0, Async::Status::Ok, source, {}});
                    return id;
                }
                void cancel(Async::RequestId) override {}
                void releaseLease(const MediaLease &lease) override { releasedLeases.push_back(lease.leaseId); }
            } resolver;
            resolver.port = server.serverPort();

            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{"example.seq", "track"}.toUri();
            player.resetQueue({track});
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200, 4000);
            player.seekTo(12000);
            NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 4000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 12100, 5000);
            NT_VERIFY(std::ranges::contains(resolver.releasedLeases, std::string("lease-1")));
            for (const std::string &req : requests) {
                NT_VERIFY(toLowerAscii(req).find("\nrange:") == std::string::npos);
            }
            player.stop();
        }

        // 3. Ranged handle: validator mismatch on Range continuation is refused and triggers re-resolve.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            int rangeRequestsV1 = 0;
            int rangeRequestsV2 = 0;
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    const std::string req = socket->readAll();
                    const auto range = parseRangeHeader(req);
                    const bool isV1 = req.find("/ranged-v1") != std::string::npos;
                    const std::int64_t total = static_cast<std::int64_t>(longWav.size());
                    if (range) {
                        const std::int64_t first = range->first;
                        const std::int64_t last = range->last
                            ? std::min<std::int64_t>(total - 1, *range->last)
                            : total - 1;
                        if (isV1) {
                            ++rangeRequestsV1;
                            const std::string corrupt(static_cast<std::size_t>(last - first + 1), '\xff');
                            socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                          "ETag: \"wrong-v2\"\r\nContent-Range: bytes "
                                          + std::to_string(first) + "-" + std::to_string(last) + "/"
                                          + std::to_string(total) + "\r\nContent-Length: "
                                          + std::to_string(corrupt.size()) + "\r\nConnection: close\r\n\r\n"
                                          + corrupt);
                        } else {
                            ++rangeRequestsV2;
                            const std::string slice = longWav.substr(static_cast<std::size_t>(first), static_cast<std::size_t>(last - first + 1));
                            socket->write("HTTP/1.1 206 Partial Content\r\nContent-Type: audio/wav\r\n"
                                          "ETag: \"v2\"\r\nContent-Range: bytes "
                                          + std::to_string(first) + "-" + std::to_string(last) + "/"
                                          + std::to_string(total) + "\r\nContent-Length: "
                                          + std::to_string(slice.size()) + "\r\nConnection: close\r\n\r\n"
                                          + slice);
                        }
                        socket->disconnectFromHost();
                    } else if (isV1) {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                                      "ETag: \"v1\"\r\nContent-Length: " + std::to_string(total)
                                      + "\r\nConnection: close\r\n\r\n" + longWav.substr(0, 24044));
                        socket->flush();
                    } else {
                        socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\n"
                                      "ETag: \"v2\"\r\nContent-Length: " + std::to_string(total)
                                      + "\r\nConnection: close\r\n\r\n" + longWav.substr(0, 24044));
                        socket->flush();
                    }
                });
            });

            struct RangedResolver final : MediaResolver {
                std::uint16_t port = 0;
                std::int64_t total = 0;
                int resolutions = 0;
                Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
                {
                    const auto id = static_cast<Async::RequestId>(++resolutions);
                    const bool revalidated = purpose == ResolvePurpose::Revalidate;
                    PlayableSource source;
                    source.url = "http://127.0.0.1:" + std::to_string(port) + "/"
                                 + (revalidated ? "ranged-v2" : "ranged-v1");
                    source.deliveryKind = "loopback-gateway";
                    source.extensionId = "example.ranged";
                    source.expiresAtMs = nowEpochMs() + 60000;
                    source.representation.mode = StreamRepresentation::Mode::Ranged;
                    source.representation.contentLength = total;
                    source.representation.etag = revalidated ? "\"v2\"" : "\"v1\"";
                    source.lease = {source.extensionId, "lease-" + std::to_string(id),
                                    track.queueOccurrenceId, {}, 0, 1, source.expiresAtMs};
                    done({id, 0, Async::Status::Ok, source, {}});
                    return id;
                }
                void cancel(Async::RequestId) override {}
            } resolver;
            resolver.port = server.serverPort();
            resolver.total = longWav.size();

            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            Track track;
            track.path = MediaRef{"example.ranged", "track"}.toUri();
            player.resetQueue({track});
            player.playAt(0);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200, 4000);
            player.seekTo(12000);
            NT_TRY_COMPARE_WITH_TIMEOUT(resolver.resolutions, 2, 5000);
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 12100, 5000);
            NT_VERIFY(rangeRequestsV1 >= 1);
            NT_VERIFY(rangeRequestsV2 >= 1);
            player.stop();
        }
    }

    void retiringPrerollingPipelineDoesNotDeadlock()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string wavPath = dir.filePathString("preroll-retire.wav");
        NT_VERIFY(writeToneWav(wavPath, 440.0, 2000));
        const std::string wavUrl = fileUrlStd(wavPath);

        // Warm GStreamer plugin registry initialization before timing teardown cycles.
        {
            GStreamerPlaybackBackend warmup;
            (void)(warmup);
        }

        // Rapidly start paused prerolls and immediately destroy the backend
        // (retirePipeline -> GST_STATE_NULL + waitForDone) while the pipeline
        // is mid-transition from READY to PAUSED.
        for (int i = 0; i < 16; ++i) {
            ElapsedTimer elapsed;
            elapsed.start();
            {
                GStreamerPlaybackBackend backend;
                backend.loadPaused(wavUrl);
                if (i % 6 > 0) {
                    NT_WAIT(i % 6);
                }
            }
            NT_VERIFY2(elapsed.elapsed() < 2000,
                     ("Iteration " + std::to_string(i) + " stalled during preroll teardown (" + std::to_string(elapsed.elapsed()) + " ms)").c_str());
        }
    }

    // Holds the streaming thread of a graph at its sink. Closing the graph waits
    // for that thread, the way it does when GStreamer itself hangs.
    struct SinkGate {
        std::mutex mutex;
        std::condition_variable changed;
        bool open = false;
        int held = 0;

        void block(GStreamerPlaybackBackend &backend)
        {
            const int before = heldNow();
            GstPad *pad = gst_element_get_static_pad(backend.m_audioSink, "sink");
            NT_VERIFY(pad != nullptr);
            gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, [](GstPad *, GstPadProbeInfo *, gpointer data) {
                auto *gate = static_cast<SinkGate *>(data);
                std::unique_lock lock(gate->mutex);
                ++gate->held;
                gate->changed.wait(lock, [gate] { return gate->open; });
                --gate->held;
                return GST_PAD_PROBE_OK;
            }, this, nullptr);
            gst_object_unref(pad);
            NT_TRY_VERIFY_WITH_TIMEOUT(heldNow() > before, 3000);
        }
        int heldNow()
        {
            const std::scoped_lock lock(mutex);
            return held;
        }
        void release()
        {
            const std::scoped_lock lock(mutex);
            open = true;
            changed.notify_all();
        }
    };

    void hungClosesDoNotBlockTheNextSong_data()
    {
        nt::addRow("shared", false);
        nt::addRow("exclusive", true);
    }

    void hungClosesDoNotBlockTheNextSong()
    {
        const bool exclusive = nt::fetch<bool>();
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 30000));
        SinkGate gate;
        GStreamerPlaybackBackend backend;
        const auto openGate = nt::makeScopeGuard([&gate] { gate.release(); });
        for (int i = 0; i < 2; ++i) {
            backend.play(fileUrlStd(path));
            NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() > 0,
                                       5000);
            gate.block(backend);
        }
        if (exclusive) backend.m_graphExclusive = true;
        backend.play(fileUrlStd(path));
        if (exclusive) {
            // The device must be free before it is opened again, so say why nothing plays.
            NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Error, 8000);
            NT_VERIFY(!backend.lastErrorMessage().empty());
            gate.release();
            NT_WAIT(500);
            backend.play(fileUrlStd(path));
        }
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() > 0, 8000);
    }

    void quittingDoesNotWaitForAHungClose()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 30000));
        SinkGate gate;
        auto backend = std::make_unique<GStreamerPlaybackBackend>();
        backend->play(fileUrlStd(path));
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() > 0, 5000);
        gate.block(*backend);
        // Ends the hang in any case, so that a failure is a result and not a hang.
        std::jthread rescue([&gate] {
            std::this_thread::sleep_for(std::chrono::seconds(9));
            gate.release();
        });
        ElapsedTimer elapsed;
        elapsed.start();
        backend.reset();
        const auto waited = elapsed.elapsed();
        gate.release();
        NT_VERIFY2(waited < 8000, ("waited " + std::to_string(waited) + " ms").c_str());
    }

    void closingWorksWithoutAFreeThread()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 30000));
        auto backend = std::make_unique<GStreamerPlaybackBackend>();
        backend->play(fileUrlStd(path));
        NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing && backend->position() > 0, 5000);
        rlimit before{};
        NT_VERIFY(::getrlimit(RLIMIT_NPROC, &before) == 0);
        const rlimit none{0, before.rlim_max};
        NT_VERIFY(::setrlimit(RLIMIT_NPROC, &none) == 0);
        const auto restore = nt::makeScopeGuard([&before] { (void)::setrlimit(RLIMIT_NPROC, &before); });
        bool refused = false;
        try {
            std::thread([] {}).join();
        } catch (const std::system_error &) {
            refused = true;
        }
        if (!refused) NT_SKIP("this user may always start threads");
        const std::weak_ptr retirements = backend->m_retirements;
        backend.reset();
        NT_VERIFY2(retirements.expired(), "the song is still closing");
    }

    void immediatePauseOnAboutToNeedNextDoesNotDeadlock()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string firstPath = dir.filePathString("immed-one.wav");
        const std::string secondPath = dir.filePathString("immed-two.wav");
        NT_VERIFY(writeToneWav(firstPath, 440.0, 2200));
        NT_VERIFY(writeToneWav(secondPath, 660.0, 2200));

        for (const bool releaseOnPause : {true, false}) {
            for (int iter = 0; iter < 1; ++iter) {
                GStreamerPlaybackBackend backend;
                PlaybackProfile profile;
                profile.releaseSinkOnPause = releaseOnPause;
                backend.setProfile(profile);

                bool pausedOnSignal = false;
                nt::SignalSpy advanced(backend.preparedTrackStarted);
                std::int64_t positionAtAdvance = -1;
                backend.preparedTrackStarted.connect([&]() {
                    positionAtAdvance = backend.position();
                });
                backend.aboutToNeedNext.connect([&]() {
                    if (pausedOnSignal) return;
                    pausedOnSignal = true;
                    backend.pause();
                });

                backend.play(fileUrlStd(firstPath));
                backend.prepareNext(fileUrlStd(secondPath));
                NT_TRY_VERIFY_WITH_TIMEOUT(pausedOnSignal, 4000);
                NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 4000);
                NT_WAIT(300);
                NT_COMPARE(advanced.count(), std::size_t{0});

                backend.resume();
                NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 5000);
                NT_COMPARE(positionAtAdvance, std::int64_t{0});
            }
        }
    }

    void nonServiceGaplessBoundaryNeverEmitsSpuriousSeek()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());

        const std::string extWavPath = dir.filePathString("ext-first.wav");
        const std::string localFirstPath = dir.filePathString("local-first.wav");
        const std::string localSecondPath = dir.filePathString("local-second.wav");
        const std::string seekFirstPath = dir.filePathString("seek-first.wav");
        const std::string seekSecondPath = dir.filePathString("seek-second.wav");
        NT_VERIFY(writeToneWav(extWavPath, 440.0, 2200));
        NT_VERIFY(writeToneWav(localFirstPath, 440.0, 2200));
        NT_VERIFY(writeToneWav(localSecondPath, 660.0, 600));
        NT_VERIFY(writeToneWav(seekFirstPath, 440.0, 2500));
        NT_VERIFY(writeToneWav(seekSecondPath, 660.0, 1500));

        const auto extWavOpt = nt::readFile(extWavPath);
        NT_VERIFY(extWavOpt.has_value());
        const std::string extWav = *extWavOpt;

        const auto eventsFor = [](const std::vector<PlaybackSessionEvent> &all, const std::string &trackPath) {
            std::vector<PlaybackSessionEvent> filtered;
            for (const auto &ev : all) {
                if (ev.trackPath == trackPath) filtered.push_back(ev);
            }
            return filtered;
        };
        const auto countKind = [](const std::vector<PlaybackSessionEvent> &evs, PlaybackSessionEvent::Kind kind) {
            int count = 0;
            for (const auto &ev : evs) {
                if (ev.kind == kind) ++count;
            }
            return count;
        };

        // 1. Extension-to-local gapless pair through the sink-pad probe path:
        //    outgoing sees started, zero seeked, then ended(natural) at its real tail.
        {
            OwnedTcpServer server;
            NT_VERIFY(server.listen());
            server.onNewConnection([&] {
                auto *socket = server.nextPendingConnection();
                socket->onReadyRead([&, socket] {
                    if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                    (void)socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: "
                                  + std::to_string(extWav.size()) + "\r\nConnection: close\r\n\r\n" + extWav);
                    socket->disconnectFromHost();
                });
            });

            struct LoopbackResolver final : MediaResolver {
                std::uint16_t port = 0;
                int resolutions = 0;
                Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
                {
                    const auto id = static_cast<Async::RequestId>(++resolutions);
                    PlayableSource source;
                    source.url = "http://127.0.0.1:" + std::to_string(port) + "/ext-first";
                    source.deliveryKind = "loopback-gateway";
                    source.extensionId = "example.gapless";
                    source.expiresAtMs = nowEpochMs() + 60000;
                    source.representation.mode = StreamRepresentation::Mode::Sequential;
                    source.lease = {source.extensionId, "lease-" + std::to_string(id),
                                    track.queueOccurrenceId, {}, 0, 1, source.expiresAtMs};
                    done({id, 0, Async::Status::Ok, source, {}});
                    return id;
                }
                void cancel(Async::RequestId) override {}
            } resolver;
            resolver.port = server.serverPort();

            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            player.setMediaResolver(&resolver);
            std::vector<PlaybackSessionEvent> events;
            player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { events.push_back(ev); });
            nt::SignalSpy advanced(backend->preparedTrackStarted);
            nt::SignalSpy errors(backend->errorOccurred);
            std::int64_t positionAtAdvance = -1;
            backend->preparedTrackStarted.connect([&]() { positionAtAdvance = backend->position(); });

            Track first;
            first.path = MediaRef{"example.gapless", "first"}.toUri();
            first.title = "ext-first";
            Track second;
            second.path = localSecondPath;
            second.title = "local-second";
            player.resetQueue({first, second});
            player.playAt(0);

            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 200,
                                     5000);
            NT_VERIFY(backend->m_audioSinkProbeId != 0);
            NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 6000);
            NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
            NT_COMPARE(errors.count(), std::size_t{0});
            NT_COMPARE(positionAtAdvance, std::int64_t{0});

            const auto outgoing = eventsFor(events, first.path);
            NT_VERIFY2(outgoing.size() >= 2, "outgoing extension session must emit started and ended");
            NT_COMPARE(outgoing.front().kind, PlaybackSessionEvent::Kind::Started);
            NT_COMPARE(countKind(outgoing, PlaybackSessionEvent::Kind::Seeked), 0);
            NT_COMPARE(outgoing.back().kind, PlaybackSessionEvent::Kind::Ended);
            NT_COMPARE(outgoing.back().endReason, PlaybackSessionEvent::EndReason::Natural);
            NT_VERIFY2(outgoing.back().positionMs > 0, "outgoing ended(natural) must keep its tail position");

            const auto successor = eventsFor(events, second.path);
            NT_VERIFY2(successor.size() >= 2, "successor local session must emit started and ended");
            NT_COMPARE(successor.front().kind, PlaybackSessionEvent::Kind::Started);
            NT_COMPARE(successor.front().gaplessFrom, outgoing.front().sessionId);
            NT_COMPARE(countKind(successor, PlaybackSessionEvent::Kind::Seeked), 0);
            NT_COMPARE(successor.back().kind, PlaybackSessionEvent::Kind::Ended);
            NT_COMPARE(successor.back().endReason, PlaybackSessionEvent::EndReason::Natural);
        }

        // 2. Local-to-local gapless pair through the no-sink-probe fallback path
        //    (m_audioSinkProbeId == 0): pollPosition detects the boundary without
        //    emitting a spurious seeked to either session.
        {
            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            std::vector<PlaybackSessionEvent> events;
            player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { events.push_back(ev); });
            nt::SignalSpy advanced(backend->preparedTrackStarted);
            nt::SignalSpy errors(backend->errorOccurred);
            std::int64_t positionAtAdvance = -1;
            backend->preparedTrackStarted.connect([&]() { positionAtAdvance = backend->position(); });

            Track first;
            first.path = localFirstPath;
            first.title = "local-first";
            Track second;
            second.path = localSecondPath;
            second.title = "local-second";
            player.resetQueue({first, second});
            player.playAt(0);

            NT_TRY_VERIFY_WITH_TIMEOUT(backend->state() == PlaybackBackend::State::Playing
                                         && backend->position() >= 200,
                                     5000);
            backend->removeAudioSinkProbe();
            NT_COMPARE(backend->m_audioSinkProbeId, 0UL);
            NT_VERIFY(!backend->m_gaplessStartQueued);

            NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 6000);
            NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
            NT_COMPARE(errors.count(), std::size_t{0});
            NT_COMPARE(positionAtAdvance, std::int64_t{0});

            const auto outgoing = eventsFor(events, first.path);
            NT_VERIFY2(outgoing.size() >= 2, "outgoing fallback session must emit started and ended");
            NT_COMPARE(outgoing.front().kind, PlaybackSessionEvent::Kind::Started);
            NT_COMPARE(countKind(outgoing, PlaybackSessionEvent::Kind::Seeked), 0);
            NT_COMPARE(outgoing.back().kind, PlaybackSessionEvent::Kind::Ended);
            NT_COMPARE(outgoing.back().endReason, PlaybackSessionEvent::EndReason::Natural);
            NT_VERIFY2(outgoing.back().positionMs > 0, "outgoing ended(natural) must keep its tail position");

            const auto successor = eventsFor(events, second.path);
            NT_VERIFY2(successor.size() >= 2, "successor fallback session must emit started and ended");
            NT_COMPARE(successor.front().kind, PlaybackSessionEvent::Kind::Started);
            NT_COMPARE(successor.front().gaplessFrom, outgoing.front().sessionId);
            NT_COMPARE(countKind(successor, PlaybackSessionEvent::Kind::Seeked), 0);
            NT_COMPARE(successor.back().kind, PlaybackSessionEvent::Kind::Ended);
            NT_COMPARE(successor.back().endReason, PlaybackSessionEvent::EndReason::Natural);
        }

        // 3. Genuine user seeks within 2 s of a gapless boundary (before the
        //    boundary while the handoff is armed, and on the successor right
        //    after the boundary) still report seeked without extra spurious seeks.
        {
            auto *backend = new GStreamerPlaybackBackend;
            PlayerCore player(backend);
            std::vector<PlaybackSessionEvent> events;
            player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { events.push_back(ev); });
            nt::SignalSpy needNext(backend->aboutToNeedNext);
            nt::SignalSpy advanced(backend->preparedTrackStarted);
            nt::SignalSpy errors(backend->errorOccurred);

            Track first;
            first.path = seekFirstPath;
            first.title = "seek-first";
            Track second;
            second.path = seekSecondPath;
            second.title = "seek-second";
            player.resetQueue({first, second});
            player.playAt(0);

            // Wait until about-to-finish has armed the handoff and we are within
            // 2 s of the 2500 ms boundary, then seek backward on the outgoing track.
            NT_TRY_VERIFY_WITH_TIMEOUT(needNext.count() >= 1 && backend->position() >= 1100, 5000);
            player.seekTo(700);

            NT_TRY_COMPARE_WITH_TIMEOUT(advanced.count(), std::size_t{1}, 7000);

            // Within 2 s after the boundary, perform a real user seek on the successor.
            NT_TRY_VERIFY_WITH_TIMEOUT(backend->position() >= 200 && backend->position() < 1100, 3000);
            player.seekTo(1000);

            NT_TRY_COMPARE_WITH_TIMEOUT(backend->state(), PlaybackBackend::State::Stopped, 5000);
            NT_COMPARE(errors.count(), std::size_t{0});

            const auto outgoing = eventsFor(events, first.path);
            NT_VERIFY(outgoing.size() >= 3);
            NT_COMPARE(outgoing.front().kind, PlaybackSessionEvent::Kind::Started);
            NT_COMPARE(countKind(outgoing, PlaybackSessionEvent::Kind::Seeked), 1);
            NT_COMPARE(outgoing.back().kind, PlaybackSessionEvent::Kind::Ended);
            NT_COMPARE(outgoing.back().endReason, PlaybackSessionEvent::EndReason::Natural);

            const auto successor = eventsFor(events, second.path);
            NT_VERIFY(successor.size() >= 3);
            NT_COMPARE(successor.front().kind, PlaybackSessionEvent::Kind::Started);
            NT_COMPARE(successor.front().gaplessFrom, outgoing.front().sessionId);
            NT_COMPARE(countKind(successor, PlaybackSessionEvent::Kind::Seeked), 1);
            NT_COMPARE(successor.back().kind, PlaybackSessionEvent::Kind::Ended);
            NT_COMPARE(successor.back().endReason, PlaybackSessionEvent::EndReason::Natural);
        }
    }

    void signalPathTellsConversionFromPadding()
    {
        SignalPath hiRes{{96000, 24, 2}, {96000, 32, 2}};
        NT_VERIFY(hiRes.intact());
        hiRes.levelChanged = true;
        NT_VERIFY(!hiRes.intact());
        NT_VERIFY(!(SignalPath{{96000, 24, 2}, {96000, 16, 2}}).intact());
        NT_VERIFY(!(SignalPath{{44100, 32, 2, true}, {44100, 32, 2}}).intact());

        nt::TempDir dir;
        const auto path = dir.filePathString("signal.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 3000));
        // What a device accepts, and whether each 16 bit sample survives it.
        const struct { const char *format; int rate; bool intact; } devices[] = {
            {"S16LE", 8000, true}, {"S32LE", 8000, true}, {"S16LE", 11025, false},
        };
        for (const auto &device : devices) {
            GStreamerPlaybackBackend backend;
            NT_VERIFY(!backend.signalPath().known());
            const std::string description = std::format(
                "capsfilter caps=audio/x-raw,format={},rate={} ! fakesink sync=true", device.format, device.rate);
            GstElement *sink = gst_parse_bin_from_description(description.c_str(), TRUE, nullptr);
            NT_VERIFY(sink != nullptr);
            g_object_set(G_OBJECT(backend.m_playbin), "audio-sink", sink, nullptr);
            gst_object_replace(reinterpret_cast<GstObject **>(&backend.m_audioSink), GST_OBJECT(sink));
            backend.play(fileUrlStd(path));
            NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 3000);
            const SignalPath signal = backend.signalPath();
            NT_COMPARE(signal.decoded.rate, 8000);
            NT_COMPARE(signal.decoded.bits, 16);
            NT_COMPARE(signal.output.rate, device.rate);
            NT_COMPARE(signal.intact(), device.intact);
            backend.stop();
        }
    }

    void profileFlagsControlSoftVolumeAndReplayGain()
    {
        GStreamerPlaybackBackend backend;

        // Default shared profile has software volume enabled and ReplayGain disabled.
        PlaybackProfile shared;
        shared.mode = "shared";
        shared.softwareVolume = true;
        shared.replayGain = false;
        backend.setProfile(shared);
        NT_VERIFY(backend.playbinSoftVolumeEnabled());
        NT_VERIFY(!backend.playbinReplayGainActive());

        // Disabling software volume clears GST_PLAY_FLAG_SOFT_VOLUME on playbin.
        PlaybackProfile noSoftVol = shared;
        noSoftVol.softwareVolume = false;
        backend.setProfile(noSoftVol);
        NT_VERIFY(!backend.playbinSoftVolumeEnabled());
        NT_VERIFY(!backend.playbinReplayGainActive());

        // Enabling ReplayGain in shared mode wires rgvolume when available.
        PlaybackProfile withRg = shared;
        withRg.replayGain = true;
        backend.setProfile(withRg);
        NT_VERIFY(backend.playbinSoftVolumeEnabled());
        GstElementFactory *rgFactory = gst_element_factory_find("rgvolume");
        const bool hasRgPlugin = (rgFactory != nullptr);
        if (rgFactory != nullptr) gst_object_unref(rgFactory);
        NT_COMPARE(backend.playbinReplayGainActive(), hasRgPlugin);

        // The mode and the pre-amp reach the element, and a change of either counts.
        const auto applied = [&backend] {
            GstElement *filter = nullptr;
            g_object_get(G_OBJECT(backend.m_playbin), "audio-filter", &filter, nullptr);
            gboolean album = FALSE;
            double preamp = 0.0;
            g_object_get(G_OBJECT(filter), "album-mode", &album, "pre-amp", &preamp, nullptr);
            gst_object_unref(filter);
            return std::pair{album != FALSE, preamp};
        };
        PlaybackProfile saved;
        applyReplayGainSettings(saved, "album", "-1.50");
        NT_COMPARE(saved.replayGainMode, std::string("album"));
        NT_COMPARE(saved.replayGainPreampDb, -1.5);
        applyReplayGainSettings(saved, "off", "90");
        NT_COMPARE(saved.replayGainMode, std::string("album"));
        NT_COMPARE(saved.replayGainPreampDb, -1.5);
        if (hasRgPlugin) {
            NT_VERIFY(applied() == std::pair(false, 0.0));
            withRg.replayGainMode = "album";
            backend.setProfile(withRg);
            NT_VERIFY(applied() == std::pair(true, 0.0));
            withRg.replayGainPreampDb = -1.5;
            backend.setProfile(withRg);
            NT_VERIFY(applied() == std::pair(true, -1.5));
        }

        // Bit-perfect mode clears GST_PLAY_FLAG_SOFT_VOLUME and never attaches rgvolume.
        PlaybackProfile bitPerfect = withRg;
        bitPerfect.mode = "bit-perfect";
        backend.setProfile(bitPerfect);
        NT_VERIFY(!backend.playbinSoftVolumeEnabled());
        NT_VERIFY(!backend.playbinReplayGainActive());
    }

    // A song is restored at its saved position before the card is switched on.
    void dsdSongKeepsItsPlaceWhileTheDeviceIsMissing()
    {
        nt::TempDir dir;
        const auto path = dir.filePathString("tone.dsf");
        NT_VERIFY(writeSilentDsf(path, 10));
        ::unsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
        const auto restore = muzaiten::native::makeScopeGuard([] {
            ::setenv("MUZAITEN_DEMO_SILENT_AUDIO", "1", 1);
        });
        GStreamerPlaybackBackend backend;
        if (!backend.dsdSupport().nativePassthrough) NT_SKIP("no native DSD plugins");
        PlaybackProfile profile;
        profile.mode = "bit-perfect";
        profile.device = "null";
        backend.setProfile(profile);
        bool present = false;
        backend.setDirectDeviceCheck([&present](const std::string &, const std::string &) {
            return PlaybackBackend::DirectDevice{present, "null", "Test card"};
        });
        backend.setOutputMode(PlaybackBackend::OutputMode::NativeDsd, "null");
        backend.loadPaused(fileUrlStd(path));
        backend.seek(4'000);
        NT_COMPARE(backend.resumePosition(), std::int64_t{4'000});

        // Play while it is still missing, then the card appears.
        backend.resume();
        NT_COMPARE(backend.state(), PlaybackBackend::State::Buffering);
        NT_COMPARE(backend.resumePosition(), std::int64_t{4'000});
        std::vector<std::int64_t> positions;
        backend.positionChanged.connect([&positions](std::int64_t position) { positions.push_back(position); });
        nt::SignalSpy finished(backend.finished);
        nt::SignalSpy errors(backend.errorOccurred);
        present = true;
        backend.retryDirectDevice();
        NT_VERIFY(backend.m_dsdActive);
        NT_COMPARE(backend.resumePosition(), std::int64_t{4'000});
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_COMPARE(errors.count(), std::size_t{0});
        NT_VERIFY(!positions.empty());
        for (const auto position : positions) NT_VERIFY(position == 0 || position >= 4'000);
        backend.stop();
    }

    // The opening is stored from a timer that runs while the stream is open.
    void completeStreamOpeningIsNotCopiedAgain()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 20000));
        const std::string wav = nt::readFile(path).value();
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                (void)socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nETag: \"v1\"\r\nContent-Length: "
                              + std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n" + wav);
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/whole";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.openingKey = "whole";
        info.extensionId = "example.opening";
        info.durationMs = 20000;
        info.representation.mode = StreamRepresentation::Mode::Ranged;
        info.representation.contentLength = static_cast<std::int64_t>(wav.size());
        info.representation.etag = "\"v1\"";
        backend.prepareServiceOpening(url, info, true);
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.serviceOpeningCacheBytes(), static_cast<std::int64_t>(wav.size()), 5000);
        const void *const stored = backend.m_openings.m_entries.at("whole").bytes.data();
        for (int i = 0; i < 6; ++i) {
            NT_WAIT(110);
            NT_VERIFY(backend.m_openingTimer.isActive());
            NT_COMPARE(static_cast<const void *>(backend.m_openings.m_entries.at("whole").bytes.data()), stored);
        }
        backend.discardPreparedServiceOpening();
    }

    // The player reads the preroll of a song and, a moment later, that it plays.
    // A seek in between must not wait for a preroll that is already over.
    void serviceSeekBetweenPrerollAndPlayingIsKept_data()
    {
        nt::addRow("sequential", false);
        nt::addRow("ranged", true);
    }

    void serviceSeekBetweenPrerollAndPlayingIsKept()
    {
        const auto ranged = nt::fetch<bool>();
        nt::TempDir dir;
        const std::string path = dir.filePathString("tone.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 30000));
        const std::string wav = nt::readFile(path).value();
        OwnedTcpServer server;
        NT_VERIFY(server.listen());
        server.onNewConnection([&] {
            auto *socket = server.nextPendingConnection();
            socket->onReadyRead([&, socket] {
                if (socket->peek(4096).find("\r\n\r\n") == std::string::npos) return;
                const auto range = parseRangeHeader(socket->readAll());
                const auto first = range ? static_cast<std::size_t>(range->first) : 0;
                socket->write(std::string(range ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes "
                                                  + std::to_string(first) + "-" + std::to_string(wav.size() - 1) + "/"
                                                  + std::to_string(wav.size()) + "\r\n"
                                                : "HTTP/1.1 200 OK\r\n")
                              + "Content-Type: audio/wav\r\nETag: \"v1\"\r\nContent-Length: "
                              + std::to_string(wav.size() - first) + "\r\nConnection: close\r\n\r\n" + wav.substr(first));
                socket->disconnectFromHost();
            });
        });
        GStreamerPlaybackBackend backend;
        backend.setStreamFetcherModeOverride(StreamFetcherMode::Host);
        backend.setServiceSourceCheck([](const std::string &) { return true; });
        nt::SignalSpy errors(backend.errorOccurred);
        const std::string url = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/song";
        PlaybackBackend::ServiceStreamInfo info;
        info.deliveryKind = "loopback-gateway";
        info.durationMs = 30000;
        if (ranged) {
            info.representation.mode = StreamRepresentation::Mode::Ranged;
            info.representation.contentLength = static_cast<std::int64_t>(wav.size());
            info.representation.etag = "\"v1\"";
        }
        backend.setSourceIdentity(MediaRef{"example.start", "song"}.toUri(), url);
        backend.setServiceStreamInfo(url, info);
        backend.play(url);
        // The step from the preroll to PLAYING needs this lock. Holding it keeps
        // the pipeline in between, where it is for a moment on every start.
        GST_STATE_LOCK(backend.m_playbin);
        const auto prerolled = [&backend] {
            GstState current = GST_STATE_NULL;
            gst_element_get_state(backend.m_playbin, &current, nullptr, 0);
            return current == GST_STATE_PAUSED;
        };
        NT_TRY_VERIFY_WITH_TIMEOUT(prerolled(), 5000);
        NT_WAIT(200);
        backend.pollBus();
        NT_VERIFY(backend.m_waitingForTargetState);
        backend.seek(16000);
        GST_STATE_UNLOCK(backend.m_playbin);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing && backend.position() >= 16300, 6000);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    // An output change reopens the song and seeks back at once, long before the
    // new pipeline has prerolled.
    void seekRightAfterAStartIsKept_data()
    {
        nt::addRow("playing", true, false);
        nt::addRow("paused", false, false);
        nt::addRow("playing-reopened", true, true);
        nt::addRow("paused-reopened", false, true);
    }

    void seekRightAfterAStartIsKept()
    {
        const auto [playing, reopened] = nt::fetch<bool, bool>();
        nt::TempDir dir;
        const std::string path = dir.filePathString("start-seek.wav");
        NT_VERIFY(writeToneWav(path, 440.0, 30'000));
        const auto url = fileUrlStd(path);
        GStreamerPlaybackBackend backend;
        if (reopened) {
            backend.play(url);
            NT_TRY_VERIFY(backend.position() > 200);
            auto profile = backend.m_profile;
            profile.replayGain = true;
            backend.setProfile(profile);
        }
        nt::SignalSpy errors(backend.errorOccurred);
        if (playing) backend.play(url);
        else backend.loadPaused(url);
        backend.seek(12'000);
        NT_COMPARE(backend.resumePosition(), std::int64_t{12'000});
        std::int64_t earliest = 12'000;
        backend.positionChanged.connect([&](std::int64_t position) { earliest = std::min(earliest, position); });

        const auto target = playing ? PlaybackBackend::State::Playing : PlaybackBackend::State::Paused;
        NT_TRY_COMPARE(backend.state(), target);
        if (playing) NT_TRY_VERIFY(backend.position() > 12'300);
        else NT_WAIT(300);
        NT_COMPARE(earliest, std::int64_t{12'000});
        NT_VERIFY(backend.position() < 16'000);
        NT_VERIFY(playing || backend.position() == 12'000);
        NT_COMPARE(backend.state(), target);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    void localRestoreSeekRoutesThroughIssueSeekAndCoalescesScrubs()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string wavPath = dir.filePathString("restore-scrub.wav");
        NT_VERIFY(writeToneWav(wavPath, 440.0, 5000));

        GStreamerPlaybackBackend backend;
        PlaybackProfile profile;
        profile.mode = "shared";
        profile.releaseSinkOnPause = true;
        backend.setProfile(profile);

        nt::SignalSpy errors(backend.errorOccurred);
        backend.play(fileUrlStd(wavPath));
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() >= 250,
                                 5000);

        // Soft-pause releases the sink and remembers the resume position.
        backend.pause();
        NT_TRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Paused, 3000);
        backend.seek(1200);
        NT_COMPARE(backend.position(), std::int64_t{1200});

        // Resume triggers a local position restore; immediately scrubbing while the
        // restore seek is pending/in-flight must coalesce cleanly without error.
        backend.resume();
        backend.seek(2400);
        backend.seek(3100);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() >= 2900
                                     && backend.position() <= 4500,
                                 5000);
        NT_COMPARE(errors.count(), std::size_t{0});
        backend.stop();
    }

    // The audio threads may run before the player gets to its seek. The song
    // waits at its saved position by itself, and only for one start.
    void startPositionHoldsTheOpening()
    {
        nt::TempDir dir;
        const std::string wavPath = dir.filePathString("saved-place.wav");
        NT_VERIFY(writeToneWav(wavPath, 440.0, 6000));
        GStreamerPlaybackBackend backend;
        std::vector<std::int64_t> positions;
        backend.positionChanged.connect([&positions](std::int64_t position) { positions.push_back(position); });
        backend.setStartPosition(3000);
        backend.play(fileUrlStd(wavPath));
        GstState current = GST_STATE_NULL, pending = GST_STATE_NULL;
        gst_element_get_state(backend.m_playbin, &current, &pending, 0);
        NT_VERIFY(current != GST_STATE_PLAYING && pending != GST_STATE_PLAYING);
        NT_COMPARE(backend.resumePosition(), std::int64_t{3000});
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        backend.seek(3000);
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() > 3200, 5000);
        for (const auto position : positions) NT_VERIFY(position == 0 || position >= 2900);

        positions.clear();
        backend.play(fileUrlStd(wavPath));
        NT_TRY_VERIFY_WITH_TIMEOUT(backend.state() == PlaybackBackend::State::Playing
                                     && backend.position() > 100, 5000);
        NT_VERIFY(backend.position() < 2900);
        backend.stop();
    }

    void gstreamerInitUsesPrivateAudioPluginRegistry()
    {
        GStreamerInit::ensureInitialized();
        NT_VERIFY(GStreamerInit::isReady());

        // Core audio playback factories must always resolve under the scoped
        // plugin scan.
        for (const char *name : {"playbin", "fakesink", "filesrc", "appsrc", "wavparse"}) {
            GstElementFactory *factory = gst_element_factory_find(name);
            NT_VERIFY2(factory != nullptr, name);
            gst_object_unref(factory);
        }

        // When GStreamerInit applies its own audio whitelist, it isolates the
        // filtered registry file from the shared desktop GStreamer cache.
        const auto envStr = [](const char *k) -> std::string {
            const char *v = std::getenv(k);
            return v ? std::string(v) : std::string();
        };
        const std::string whitelist = envStr("GST_PLUGIN_LOADING_WHITELIST");
        if (!whitelist.empty()) {
            const std::string registry = envStr("GST_REGISTRY_1_0");
            NT_VERIFY(!registry.empty());
            const std::string stateRoot = envStr("MUZAITEN_STATE_ROOT");
            if (!stateRoot.empty()) {
                NT_VERIFY2(registry.starts_with(stateRoot + "/cache/gstreamer-1.0/"),
                         registry.c_str());
            } else {
                NT_VERIFY2(registry.find("/muzaiten/gstreamer-1.0/") != std::string::npos,
                         registry.c_str());
            }
        }
    }

    // Every start is given up right after its thread was made, which PipeWire
    // can wait for forever when that thread has not reached its loop yet.
    void startWithoutPipeWireDoesNotHang()
    {
        if (!PipeWireStreamWatch::supported()) NT_SKIP("built without PipeWire");
        const nt::ScopedEnv remote("PIPEWIRE_REMOTE", "muzaiten-test-no-such-daemon");
        const auto starts = std::make_shared<std::atomic<int>>(0);
        const auto refused = std::make_shared<std::atomic<bool>>(true);
        std::promise<void> done;
        auto ended = done.get_future();
        // A hung start cannot be joined, so it must not hold up the report.
        auto *loop = &muzaiten::native::EventLoop::requireCurrent();
        std::thread([loop, starts, refused, done = std::move(done)]() mutable {
            PipeWireStreamWatch watch(loop);
            for (; *starts < 2000; ++*starts) {
                if (watch.start("muzaiten-test")) *refused = false;
            }
            done.set_value();
        }).detach();
        const auto finished = ended.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
        NT_VERIFY2(finished, ("hangs in start " + std::to_string(*starts + 1)).c_str());
        NT_VERIFY(*refused);
    }
};

NT_MAIN(GStreamerPlaybackTest)
