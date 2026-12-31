#include "app/StoreFile.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "native_test/NativeSockets.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "scrobble/LastFmScrobbler.h"
#define private public
#include "scrobble/ListenBrainzScrobbler.h"
#undef private
#include "scrobble/ListenBrainzHub.h"
#include "scrobble/ListenBrainzUrl.h"
#include "scrobble/ListenHistoryStore.h"
#include "scrobble/ScrobbleDestination.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <semaphore>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

using muzaiten::native::Json;

// A minimal stand-in for a ListenBrainz-compatible server. It answers whatever
// status it is told to, which is the whole point: the tests below are about how
// one destination's answer affects the others, not about protocol detail.
class FakeServer final {
public:
    explicit FakeServer(int status)
        : m_status(status)
    {
        m_server.onConnection([this](std::unique_ptr<nt::TestSocket> rawSocket) {
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(rawSocket));
            m_sockets.push_back(socket);
            nt::TestSocket *key = socket.get();
            socket->onReadyRead([this, socket, key]() {
                m_buffers[key] += socket->readAll();
                const std::string &buffer = m_buffers[key];
                const std::size_t headerEnd = buffer.find("\r\n\r\n");
                if (headerEnd == std::string::npos) {
                    return;
                }
                const std::string head = buffer.substr(0, headerEnd);
                int declared = 0;
                const std::size_t lengthAt = head.find("Content-Length:");
                if (lengthAt != std::string::npos) {
                    const std::size_t cr = head.find('\r', lengthAt);
                    const std::string lenStr(muzaiten::native::trim(
                        head.substr(lengthAt + 15, cr == std::string::npos ? std::string::npos : cr - lengthAt - 15)));
                    try {
                        declared = std::stoi(lenStr);
                    } catch (...) {
                        declared = 0;
                    }
                }
                if (buffer.size() < headerEnd + 4 + static_cast<std::size_t>(std::max(0, declared))) {
                    return;
                }

                int status = m_status;
                if (head.starts_with("POST")) {
                    ++m_submitCount;
                    m_bodies.push_back(buffer.substr(headerEnd + 4, static_cast<std::size_t>(std::max(0, declared))));
                    if (!m_refusedText.empty() && m_bodies.back().find(m_refusedText) != std::string::npos) {
                        status = 400;
                    } else if (status == 200) {
                        m_acceptedBodies.push_back(m_bodies.back());
                    }
                }
                const std::string body = status == 200 ? std::string(R"({"status":"ok","valid":true})")
                                                       : std::string(R"({"code":401,"error":"Invalid token"})");
                socket->write("HTTP/1.1 " + std::to_string(status) + " X\r\n"
                              "Content-Type: application/json\r\n"
                              "Content-Length: " + std::to_string(body.size()) + "\r\n"
                              + (m_status == 429 ? std::string("X-RateLimit-Reset-In: 1\r\n") : std::string())
                              + "Connection: close\r\n\r\n" + body);
                socket->flush();
                socket->disconnectFromHost();
                m_buffers.erase(key);
            });
        });
    }

    bool listen(std::uint16_t port = 0) { return m_server.listen(port); }
    void close() { m_server.close(); }
    std::uint16_t serverPort() const { return m_server.serverPort(); }

    std::string apiRoot() const
    {
        return ListenBrainzUrl::normalizeBase("http://127.0.0.1:" + std::to_string(serverPort())).apiRoot;
    }

    int submitCount() const { return m_submitCount; }
    const std::vector<std::string> &submittedBodies() const { return m_bodies; }
    void setStatus(int status) { m_status = status; }
    // Refuses, like ListenBrainz, a whole submission that contains this text.
    void refuseSubmissionsWith(std::string text) { m_refusedText = std::move(text); }
    int timesAccepted(std::string_view title) const
    {
        const std::string needle = "\"track_name\":\"" + std::string(title) + "\"";
        int count = 0;
        for (const std::string &body : m_acceptedBodies) {
            for (std::size_t at = body.find(needle); at != std::string::npos; at = body.find(needle, at + 1)) {
                ++count;
            }
        }
        return count;
    }

private:
    nt::TestTcpServer m_server;
    int m_status = 200;
    int m_submitCount = 0;
    std::vector<std::string> m_bodies;
    std::vector<std::string> m_acceptedBodies;
    std::string m_refusedText;
    std::vector<std::shared_ptr<nt::TestSocket>> m_sockets;
    std::unordered_map<nt::TestSocket *, std::string> m_buffers;
};

Track makeTrack(const std::string &title)
{
    Track track;
    track.title = title;
    track.artistName = "Artist";
    track.albumTitle = "Album";
    track.path = "/music/" + title + ".flac";
    track.durationMs = 200000;
    return track;
}

class HoldingHttpServer final {
public:
    HoldingHttpServer()
    {
        m_server.onConnection([this](std::unique_ptr<nt::TestSocket> rawSocket) {
            auto socket = std::shared_ptr<nt::TestSocket>(std::move(rawSocket));
            m_sockets.push_back(socket);
            nt::TestSocket *key = socket.get();
            socket->onReadyRead([this, socket, key]() {
                m_buffers[key] += socket->readAll();
                const std::string &buffer = m_buffers[key];
                const std::size_t headerEnd = buffer.find("\r\n\r\n");
                if (headerEnd == std::string::npos) return;
                const std::string head = buffer.substr(0, headerEnd);
                int contentLength = 0;
                const auto lines = muzaiten::native::split(head, '\n', true);
                for (std::string_view rawLine : lines) {
                    const std::string_view line = muzaiten::native::trim(rawLine);
                    if (muzaiten::native::toLowerAscii(line).starts_with("content-length:")) {
                        try {
                            contentLength = std::stoi(std::string(muzaiten::native::trim(line.substr(15))));
                        } catch (...) {
                            contentLength = 0;
                        }
                    }
                }
                if (buffer.size() < headerEnd + 4 + static_cast<std::size_t>(std::max(0, contentLength))) return;
                const std::string_view firstLineStr = lines.empty() ? std::string_view() : muzaiten::native::trim(lines.front());
                const auto firstLine = muzaiten::native::split(firstLineStr, ' ', true);
                const std::string method = firstLine.size() > 0 ? std::string(firstLine[0]) : std::string();
                const std::string path = firstLine.size() > 1 ? std::string(firstLine[1]) : std::string();
                if (method == "POST") {
                    paths.push_back(path);
                    bodies.push_back(buffer.substr(headerEnd + 4, static_cast<std::size_t>(std::max(0, contentLength))));
                } else if (method == "GET") {
                    getPaths.push_back(path);
                }
                m_buffers.erase(key);
                if (hold) {
                    held.push_back(socket);
                    return;
                }
                const std::string okBody = path.starts_with("/2.0/")
                    ? std::string(R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)")
                    : std::string(R"({"status":"ok"})");
                const std::string ct = path.starts_with("/2.0/")
                    ? std::string("application/xml") : std::string("application/json");
                socket->write("HTTP/1.1 200 OK\r\nContent-Type: " + ct
                              + "\r\nContent-Length: " + std::to_string(okBody.size())
                              + "\r\nConnection: close\r\n\r\n" + okBody);
                socket->flush();
                socket->disconnectFromHost();
            });
        });
    }

    bool listen(std::uint16_t port = 0) { return m_server.listen(port); }
    void close() { m_server.close(); }
    std::uint16_t serverPort() const { return m_server.serverPort(); }

    std::vector<std::string> paths;
    std::vector<std::string> getPaths;
    std::vector<std::string> bodies;
    std::deque<std::shared_ptr<nt::TestSocket>> held;
    bool hold = true;

    void releaseOne(int status, std::string_view contentType, std::string_view body)
    {
        if (held.empty()) return;
        auto socket = std::move(held.front());
        held.pop_front();
        if (!socket || socket->isUnconnected()) return;
        const std::string statusLine = status == 200
            ? std::string("HTTP/1.1 200 OK")
            : ("HTTP/1.1 " + std::to_string(status) + " Error");
        socket->write(statusLine + "\r\n"
                      "Content-Type: " + std::string(contentType) + "\r\n"
                      "Content-Length: " + std::to_string(body.size()) + "\r\n"
                      "Connection: close\r\n\r\n" + std::string(body));
        socket->flush();
        socket->disconnectFromHost();
    }

private:
    nt::TestTcpServer m_server;
    std::vector<std::shared_ptr<nt::TestSocket>> m_sockets;
    std::unordered_map<nt::TestSocket *, std::string> m_buffers;
};

} // namespace

class ListenBrainzMultiDestinationTest final {
public:
    NT_SUITE(ListenBrainzMultiDestinationTest)
        NT_CASE(aRejectedTokenDisablesOnlyItsOwnDestination)
        NT_CASE(anUnreachableDestinationDoesNotStallTheOthers)
        NT_CASE(validationReportsPerDestination)
        NT_CASE(anUnansweredTestIsNotARejection)
        NT_DATA_CASE(transientFailuresDoNotDisableADestination)
        NT_CASE(aRateLimitHoldsBackNewListensUntilItIsOver)
        NT_CASE(enablingMidTrackAnnouncesWhatIsPlaying)
        NT_CASE(adoptingTheSameTrackTwiceAnnouncesItOnce)
        NT_CASE(inFlightListenBrainzDeduplicatesAcrossDisconnectAndOfflineToggle)
        NT_CASE(submissionsStayWithTheConfiguredServer)
        NT_CASE(inFlightLastFmDeduplicatesAcrossDisconnectAndOfflineToggle)
        NT_CASE(pendingMarkOwedAcknowledgesOnceAcrossBothScrobblers)
        NT_CASE(retainedHttpAcknowledgementSurvivesTemporaryLocalWriteFailure)
        NT_CASE(aLastingLocalWriteFailureIsRetriedLessOftenAndReportedOnce)
        NT_CASE(credentialPendingAndRetryPreserveInFlightAcrossBothScrobblers)
        NT_CASE(clearPendingWhilePostInFlightDoesNotStallSubsequentListens)
        NT_CASE(bridgedRaiseIgnoreTriggerRetainsHttp200WithoutReposting)
        NT_CASE(confirmedOfflineDisconnectRetiresInFlightFailureAcrossBothScrobblers)
        NT_CASE(pendingMarkOwedReplayRaiseIgnorePreservesNativeObligationThroughSettlement)
        NT_CASE(mixedBatchRetainsExactDeliveredCountAcrossPartialLocalRetry)
        NT_CASE(singleDestinationDisableAndReenableDoesNotDuplicatePost)
        NT_CASE(lastFmTracksAcceptedAndIgnoredDispositionsDirectlyAndAcrossLocalRetry)
        NT_CASE(lastFmSendsAnUnclearBatchAgainInSmallerParts)
        NT_CASE(lastFmKeepsAListenIgnoredWithoutAReason)
        NT_CASE(lastFmDailyLimitKeepsRefusedListensPending)
        NT_CASE(permitRevokedAfterSkipSettlementPreventsPostAcrossBothScrobblers)
        NT_CASE(restartingWhileOfflineSettlesPersistedHttp200WithoutDuplicatePostAcrossBothScrobblers)
        NT_CASE(oldFormatSparseMarkOwedDoesNotBlockUnrelatedBridgedWorker)
        NT_CASE(clearPendingWhileOfflineFencesHeldReplyAndRequeueAcrossBothScrobblers)
        NT_CASE(transientReceiptWriteFailureRetriesThroughLifecycleWithoutDuplicatePost)
        NT_CASE(linearizedPermitRevocationAtDispatchBoundaryCoversBacklogNowPlayingAndValidateToken)
        NT_CASE(bridgedEpochDriftDoesNotRepostFreshNativeListensAcrossBothScrobblers)
        NT_CASE(coherentBacklogReadNeverSendsFreshObligationUnderStaleEpoch)
        NT_CASE(listenBrainzSubmissionClientVersionUsesSchemaInteger)
        NT_CASE(listenBrainzSubmissionHoldsOnlyWellFormedMusicBrainzIds)
        NT_CASE(lastFmDropsOnlyTheRefusedListenOfABatch)
        NT_CASE(oneRefusedListenDoesNotHoldUpOrDisableADestination)
        NT_CASE(aServerThatRefusesEveryListenIsNotFlooded)
        NT_CASE(refusedListensTakeTurnsWhileNewOnesArrive)
        NT_CASE(anUntitledSongIsSentUnderItsFileName)
    NT_END_SUITE()

    void aRejectedTokenDisablesOnlyItsOwnDestination();
    void anUnreachableDestinationDoesNotStallTheOthers();
    void validationReportsPerDestination();
    void anUnansweredTestIsNotARejection();
    void transientFailuresDoNotDisableADestination_data();
    void transientFailuresDoNotDisableADestination();
    void aRateLimitHoldsBackNewListensUntilItIsOver();
    void enablingMidTrackAnnouncesWhatIsPlaying();
    void adoptingTheSameTrackTwiceAnnouncesItOnce();
    void inFlightListenBrainzDeduplicatesAcrossDisconnectAndOfflineToggle();
    void submissionsStayWithTheConfiguredServer();
    void inFlightLastFmDeduplicatesAcrossDisconnectAndOfflineToggle();
    void pendingMarkOwedAcknowledgesOnceAcrossBothScrobblers();
    void retainedHttpAcknowledgementSurvivesTemporaryLocalWriteFailure();
    void aLastingLocalWriteFailureIsRetriedLessOftenAndReportedOnce();
    void credentialPendingAndRetryPreserveInFlightAcrossBothScrobblers();
    void clearPendingWhilePostInFlightDoesNotStallSubsequentListens();
    void bridgedRaiseIgnoreTriggerRetainsHttp200WithoutReposting();
    void confirmedOfflineDisconnectRetiresInFlightFailureAcrossBothScrobblers();
    void pendingMarkOwedReplayRaiseIgnorePreservesNativeObligationThroughSettlement();
    void mixedBatchRetainsExactDeliveredCountAcrossPartialLocalRetry();
    void singleDestinationDisableAndReenableDoesNotDuplicatePost();
    void lastFmTracksAcceptedAndIgnoredDispositionsDirectlyAndAcrossLocalRetry();
    void lastFmSendsAnUnclearBatchAgainInSmallerParts();
    void lastFmKeepsAListenIgnoredWithoutAReason();
    void lastFmDailyLimitKeepsRefusedListensPending();
    void permitRevokedAfterSkipSettlementPreventsPostAcrossBothScrobblers();
    void restartingWhileOfflineSettlesPersistedHttp200WithoutDuplicatePostAcrossBothScrobblers();
    void oldFormatSparseMarkOwedDoesNotBlockUnrelatedBridgedWorker();
    void clearPendingWhileOfflineFencesHeldReplyAndRequeueAcrossBothScrobblers();
    void transientReceiptWriteFailureRetriesThroughLifecycleWithoutDuplicatePost();
    void linearizedPermitRevocationAtDispatchBoundaryCoversBacklogNowPlayingAndValidateToken();
    void bridgedEpochDriftDoesNotRepostFreshNativeListensAcrossBothScrobblers();
    void coherentBacklogReadNeverSendsFreshObligationUnderStaleEpoch();
    void listenBrainzSubmissionClientVersionUsesSchemaInteger();
    void listenBrainzSubmissionHoldsOnlyWellFormedMusicBrainzIds();
    void lastFmDropsOnlyTheRefusedListenOfABatch();
    void oneRefusedListenDoesNotHoldUpOrDisableADestination();
    void aServerThatRefusesEveryListenIsNotFlooded();
    void refusedListensTakeTurnsWhileNewOnesArrive();
    void anUntitledSongIsSentUnderItsFileName();
};

void ListenBrainzMultiDestinationTest::aRejectedTokenDisablesOnlyItsOwnDestination()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");

    FakeServer healthy(200);
    FakeServer rejecting(401);
    NT_VERIFY(healthy.listen());
    NT_VERIFY(rejecting.listen());

    ScrobbleDestinationSet destinations;
    const std::string goodId = destinations.addCustom("Healthy", healthy.apiRoot(), true);
    const std::string badId = destinations.addCustom("Rejecting", rejecting.apiRoot(), true);

    {
        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        store.recordListen(makeTrack("One"), 1000, {goodId, badId});
        store.recordListen(makeTrack("Two"), 2000, {goodId, badId});
        NT_COMPARE(store.pendingCount(goodId), 2);
        NT_COMPARE(store.pendingCount(badId), 2);
    }

    ListenBrainzHub hub;
    nt::SignalSpy disabled(hub.disabledAfterFailures);
    hub.configure(
        destinations, [](const std::string &) { return std::string("token"); }, true, StoreFixtureFile::at(historyPath));

    // The rejecting destination turns itself off, and says which one it was.
    NT_TRY_VERIFY_WITH_TIMEOUT(disabled.count() >= 1, 10000);
    NT_COMPARE(disabled.count(), 1u);
    NT_COMPARE(std::get<0>(disabled.first()), badId);

    ListenHistoryStore store(historyPath);
    // The healthy destination delivered both listens regardless.
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(goodId), 0, 10000);
    NT_COMPARE(store.sentCount(goodId), 2);
    // The rejected one kept its backlog: a bad token loses no history.
    NT_COMPARE(store.pendingCount(badId), 2);
    NT_COMPARE(store.sentCount(badId), 0);
}

void ListenBrainzMultiDestinationTest::anUnreachableDestinationDoesNotStallTheOthers()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");

    FakeServer healthy(200);
    NT_VERIFY(healthy.listen());

    // A port nothing is listening on: the request fails at connect time rather
    // than returning a status, which is the ordinary "server is down" case.
    FakeServer closed(200);
    NT_VERIFY(closed.listen());
    const std::string closedRoot = closed.apiRoot();
    closed.close();

    ScrobbleDestinationSet destinations;
    const std::string goodId = destinations.addCustom("Healthy", healthy.apiRoot(), true);
    const std::string downId = destinations.addCustom("Down", closedRoot, true);

    {
        ListenHistoryStore store(historyPath);
        store.recordListen(makeTrack("One"), 1000, {goodId, downId});
        store.recordListen(makeTrack("Two"), 2000, {goodId, downId});
    }

    ListenBrainzHub hub;
    nt::SignalSpy failed(hub.submissionFailed);
    hub.configure(
        destinations, [](const std::string &) { return std::string("token"); }, true, StoreFixtureFile::at(historyPath));

    ListenHistoryStore store(historyPath);
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(goodId), 0, 10000);
    NT_COMPARE(store.sentCount(goodId), 2);

    // The unreachable one reported its own failure and kept its backlog to
    // retry, without ever holding up the healthy destination.
    NT_TRY_VERIFY_WITH_TIMEOUT(failed.count() >= 1, 10000);
    NT_COMPARE(std::get<0>(failed.first()), downId);
    NT_COMPARE(store.pendingCount(downId), 2);
}

void ListenBrainzMultiDestinationTest::transientFailuresDoNotDisableADestination_data()
{
    nt::addRow("unreachable", 0);
    nt::addRow("server-unavailable", 503);
}

void ListenBrainzMultiDestinationTest::transientFailuresDoNotDisableADestination()
{
    const int status = nt::fetch<int>();
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");

    FakeServer closed(status);
    NT_VERIFY(closed.listen());
    const std::string closedRoot = closed.apiRoot();
    if (status == 0) closed.close();

    ScrobbleDestinationSet destinations;
    const std::string downId = destinations.addCustom("Down", closedRoot, true);
    {
        ListenHistoryStore store(historyPath);
        store.recordListen(makeTrack("One"), 1000, {downId});
    }

    ListenBrainzHub hub;
    nt::SignalSpy failed(hub.submissionFailed);
    nt::SignalSpy disabled(hub.disabledAfterFailures);
    hub.configure(
        destinations, [](const std::string &) { return std::string("token"); }, true, StoreFixtureFile::at(historyPath));

    // Repeated transient failures must preserve delivery obligations.
    for (int attempt = 0; attempt < 5; ++attempt) {
        NT_TRY_VERIFY_WITH_TIMEOUT(failed.count() >= static_cast<std::size_t>(attempt + 1), 10000);
        hub.uploadBacklog(downId);
    }

    NT_COMPARE(disabled.count(), 0u);
    ListenHistoryStore store(historyPath);
    NT_COMPARE(store.pendingCount(downId), 1);
}

void ListenBrainzMultiDestinationTest::aRateLimitHoldsBackNewListensUntilItIsOver()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");
    FakeServer server(429);
    NT_VERIFY(server.listen());

    ScrobbleDestinationSet destinations;
    const std::string id = destinations.addCustom("Limited", server.apiRoot(), true);
    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.recordListen(makeTrack("One"), 1000, {id}) > 0);

    ListenBrainzHub hub;
    nt::SignalSpy disabled(hub.disabledAfterFailures);
    hub.configure(
        destinations, [](const std::string &) { return std::string("token"); }, true, StoreFixtureFile::at(historyPath));
    NT_TRY_COMPARE_WITH_TIMEOUT(server.submitCount(), 1, 10000);
    NT_WAIT(200);
    server.setStatus(200);

    // The next finished song and its "playing now" update wait as well.
    NT_VERIFY(store.recordListen(makeTrack("Two"), 2000, {id}) > 0);
    hub.trackStarted(makeTrack("Three"));
    hub.uploadBacklog(id);
    NT_WAIT(300);
    NT_COMPARE(server.submitCount(), 1);
    NT_COMPARE(store.pendingCount(id), 2);

    // Both listens go out without another trigger once the time is over.
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(id), 0, 10000);
    NT_COMPARE(server.submitCount(), 2);
    NT_COMPARE(disabled.count(), 0u);
}

void ListenBrainzMultiDestinationTest::validationReportsPerDestination()
{
    nt::TempDir dir;
    FakeServer accepting(200);
    FakeServer rejecting(401);
    NT_VERIFY(accepting.listen());
    NT_VERIFY(rejecting.listen());

    ListenBrainzHub hub;
    nt::SignalSpy validated(hub.tokenValidated);

    // Neither destination is configured: testing a server the user has typed but
    // not saved is the normal case when adding one.
    const std::string acceptedId = "c144daa3-617d-497d-82c4-f22d915aa354";
    const std::string rejectedId = "d31ed0b2-1dd3-49d4-b659-7849e06d4b07";
    hub.validateToken(acceptedId, 1, accepting.apiRoot(), "token");
    hub.validateToken(rejectedId, 2, rejecting.apiRoot(), "token");

    NT_TRY_COMPARE_WITH_TIMEOUT(validated.count(), 2u, 10000);

    // Each answer carries back the request it belongs to, alongside its verdict.
    std::unordered_map<std::string, ScrobbleTestResult::Outcome> results;
    std::unordered_map<std::string, std::uint64_t> requests;
    for (const auto &call : validated) {
        results[std::get<0>(call)] = std::get<2>(call).outcome;
        requests[std::get<0>(call)] = std::get<1>(call);
    }
    NT_COMPARE(results.at(acceptedId), ScrobbleTestResult::Outcome::Accepted);
    NT_COMPARE(results.at(rejectedId), ScrobbleTestResult::Outcome::Rejected);
    NT_COMPARE(requests.at(acceptedId), 1u);
    NT_COMPARE(requests.at(rejectedId), 2u);
}

// A server that never answers is not a server that refused the token: the two
// call for different fixes, and only one of them is the user's credentials.
void ListenBrainzMultiDestinationTest::anUnansweredTestIsNotARejection()
{
    FakeServer down(200);
    NT_VERIFY(down.listen());
    const std::string downRoot = down.apiRoot();
    down.close();

    ListenBrainzHub hub;
    nt::SignalSpy validated(hub.tokenValidated);
    hub.validateToken("c144daa3-617d-497d-82c4-f22d915aa354", 1, downRoot, "token");

    NT_TRY_COMPARE_WITH_TIMEOUT(validated.count(), 1u, 10000);
    const ScrobbleTestResult result = std::get<2>(validated.first());
    NT_COMPARE(result.outcome, ScrobbleTestResult::Outcome::Unanswered);
    NT_VERIFY(!result.error.empty());
}

void ListenBrainzMultiDestinationTest::enablingMidTrackAnnouncesWhatIsPlaying()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");

    FakeServer server(200);
    NT_VERIFY(server.listen());

    ScrobbleDestinationSet destinations;
    const std::string id = destinations.addCustom("Server", server.apiRoot(), false);

    ListenBrainzHub hub;
    const auto tokenFor = [](const std::string &) { return std::string("token"); };
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));

    // A track starts while the destination is off: nothing is sent.
    hub.trackStarted(makeTrack("One"));
    NT_WAIT(200);
    NT_COMPARE(server.submitCount(), 0);

    // Turning it on mid-track announces what is already playing instead of
    // waiting for the next track.
    NT_VERIFY(destinations.setEnabled(id, true));
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));
    hub.adoptCurrentTrack(makeTrack("One"), true);

    NT_TRY_COMPARE_WITH_TIMEOUT(server.submitCount(), 1, 10000);
    const auto parsed = muzaiten::native::parseJsonObject(server.submittedBodies().front());
    NT_VERIFY(parsed.has_value());
    const Json &body = *parsed;
    NT_COMPARE(muzaiten::native::getString(body, "listen_type"), std::string("playing_now"));
    const auto *payload = muzaiten::native::getArray(body, "payload");
    NT_VERIFY(payload != nullptr && !payload->empty());
    const auto *metadata = muzaiten::native::getObject((*payload)[0], "track_metadata");
    NT_VERIFY(metadata != nullptr);
    NT_COMPARE(muzaiten::native::getString(*metadata, "track_name"), std::string("One"));
}

void ListenBrainzMultiDestinationTest::adoptingTheSameTrackTwiceAnnouncesItOnce()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");

    FakeServer server(200);
    NT_VERIFY(server.listen());

    ScrobbleDestinationSet destinations;
    destinations.addCustom("Server", server.apiRoot(), true);

    ListenBrainzHub hub;
    const auto tokenFor = [](const std::string &) { return std::string("token"); };
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));
    hub.adoptCurrentTrack(makeTrack("One"), true);
    NT_TRY_COMPARE_WITH_TIMEOUT(server.submitCount(), 1, 10000);

    // Saving settings again re-applies the same configuration; a destination
    // that has already announced this track must not announce it once more.
    hub.configure(destinations, tokenFor, true, StoreFixtureFile::at(historyPath));
    hub.adoptCurrentTrack(makeTrack("One"), true);
    NT_WAIT(500);
    NT_COMPARE(server.submitCount(), 1);
}

void ListenBrainzMultiDestinationTest::inFlightListenBrainzDeduplicatesAcrossDisconnectAndOfflineToggle()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const StoreFile historyFile = StoreFixtureFile::at(historyPath);
    const std::string destId = "c144daa3-617d-497d-82c4-f22d915aa354";

    HoldingHttpServer server;
    NT_VERIFY(server.listen(0));
    const std::string apiRoot = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/lb/1";
    const std::string movedRoot = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/lb-moved/1";

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());

    ListenBrainzScrobbler scrobbler;
    nt::SignalSpy disabled(scrobbler.disabledAfterFailures);

    // (a) HTTP 200 arrives while disconnect permit is invalidated, then same route is restored.
    {
        NT_VERIFY(store.recordListen(makeTrack("PendingDisconnect"), 1000, {destId}) > 0);
        auto permit1 = makeScrobblePermit();
        scrobbler.configureWithPermit(permit1, destId, "LB", apiRoot,
                                      true, true, "tok-1", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);

        // Simulate disconnect starting: permit is invalidated before the HTTP 200 arrives.
        revokeScrobblePermit(permit1);
        server.releaseOne(200, "application/json", R"({"status":"ok"})");
        NT_WAIT(150);
        // Must not settle while disconnect outcome is unknown.
        NT_COMPARE(store.pendingCount(destId), 1);

        // Disconnect denied -> restore same route with a fresh permit: must settle
        // the retained HTTP 200 once and send zero second POST.
        auto permit2 = makeScrobblePermit();
        scrobbler.configureWithPermit(permit2, destId, "LB", apiRoot,
                                      true, true, "tok-1", historyFile, {},
                                      /*preserveSameRouteInFlight=*/true);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);
    }

    // (b) Going offline and back online while HTTP 200 is held sends zero duplicate POST.
    {
        const std::size_t before = server.paths.size();
        NT_VERIFY(store.recordListen(makeTrack("OfflineToggle"), 2000, {destId}) > 0);
        scrobbler.uploadBacklog();
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), before + 1);

        // Toggle offline (including empty token as AppCore does) and back online.
        scrobbler.configure(destId, "LB", apiRoot, true, false, std::string(), historyFile);
        scrobbler.configure(destId, "LB", apiRoot, true, true, "tok-1", historyFile);
        NT_WAIT(200);
        NT_COMPARE(server.paths.size(), before + 1);
        NT_COMPARE(store.pendingCount(destId), 1);

        server.releaseOne(200, "application/json", R"({"status":"ok"})");
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        NT_COMPARE(server.paths.size(), before + 1);
    }

    // (c) Stale-route control: changing credential/endpoint while 401 is buffered
    // discards the old outcome cleanly and delivers on the new route.
    {
        const std::size_t before = server.paths.size();
        NT_VERIFY(store.recordListen(makeTrack("StaleControl"), 3000, {destId}) > 0);
        auto permitOld = makeScrobblePermit();
        scrobbler.configureWithPermit(permitOld, destId, "LB", apiRoot,
                                      true, true, "tok-1", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), before + 1);

        revokeScrobblePermit(permitOld);
        server.releaseOne(401, "application/json", R"({"code":401,"error":"stale"})");
        NT_WAIT(150);

        server.hold = false;
        auto permitNew = makeScrobblePermit();
        scrobbler.configureWithPermit(permitNew, destId, "LB", movedRoot,
                                      true, true, "tok-2", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        NT_COMPARE(disabled.count(), 0u);
        NT_VERIFY(server.paths.back().starts_with("/lb-moved/1/"));
    }
}

void ListenBrainzMultiDestinationTest::submissionsStayWithTheConfiguredServer()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const std::string destId = "c144daa3-617d-497d-82c4-f22d915aa354";
    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.recordListen(makeTrack("Redirected"), 1000, {destId}) > 0);

    // 307 repeats the POST with its body and headers when it is followed.
    HoldingHttpServer configured;
    nt::TestTcpServer other;
    NT_VERIFY(configured.listen(0));
    NT_VERIFY(other.listen());
    int reached = 0;
    other.onNewConnection([&reached] { ++reached; });
    const std::string location = "http://127.0.0.1:" + std::to_string(other.serverPort()) + "/1/submit-listens";

    ListenBrainzScrobbler scrobbler;
    scrobbler.configure(destId, "LB", "http://127.0.0.1:" + std::to_string(configured.serverPort()) + "/1",
                        true, true, "synthetic-token", StoreFixtureFile::at(historyPath));
    NT_TRY_COMPARE_WITH_TIMEOUT(configured.held.size(), 1u, 10000);
    configured.releaseOne(307, "text/plain\r\nLocation: " + location, "");
    NT_WAIT(300);
    NT_COMPARE(reached, 0);
    NT_COMPARE(store.pendingCount(destId), 1);
}

void ListenBrainzMultiDestinationTest::inFlightLastFmDeduplicatesAcrossDisconnectAndOfflineToggle()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    const StoreFile historyFile = StoreFixtureFile::at(historyPath);
    const std::string destId = ListenHistoryStore::LastFm;

    HoldingHttpServer server;
    NT_VERIFY(server.listen(0));
    const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/";
    const std::string movedEndpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/moved";
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string invalidSessionXml =
        R"(<lfm status="failed"><error code="9">Invalid session key</error></lfm>)";

    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.isOpen());

    LastFmScrobbler scrobbler;
    scrobbler.setApiEndpoint(endpoint);
    nt::SignalSpy disabled(scrobbler.disabledAfterFailures);

    // (a) HTTP 200 arrives while disconnect permit is invalidated, then same route is restored.
    {
        NT_VERIFY(store.recordListen(makeTrack("LastFmDisconnect"), 1000, {destId}) > 0);
        auto permit1 = makeScrobblePermit();
        scrobbler.configureWithPermit(permit1, true, true, "key-1", "sec-1",
                                      "sk-1", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);

        revokeScrobblePermit(permit1);
        server.releaseOne(200, "application/xml", okXml);
        NT_WAIT(150);
        NT_COMPARE(store.pendingCount(destId), 1);

        auto permit2 = makeScrobblePermit();
        scrobbler.configureWithPermit(permit2, true, true, "key-1", "sec-1",
                                      "sk-1", historyFile, {},
                                      /*preserveSameRouteInFlight=*/true);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);
    }

    // (b) Going offline and back online while HTTP 200 is held sends zero duplicate POST.
    {
        const std::size_t before = server.paths.size();
        NT_VERIFY(store.recordListen(makeTrack("LastFmOffline"), 2000, {destId}) > 0);
        scrobbler.uploadBacklog();
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), before + 1);

        scrobbler.configure(true, false, "key-1", "sec-1", std::string(), historyFile);
        scrobbler.configure(true, true, "key-1", "sec-1", "sk-1", historyFile);
        NT_WAIT(200);
        NT_COMPARE(server.paths.size(), before + 1);
        NT_COMPARE(store.pendingCount(destId), 1);

        server.releaseOne(200, "application/xml", okXml);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        NT_COMPARE(server.paths.size(), before + 1);
    }

    // (c) Stale-route control: changing session key/endpoint while error 9 is
    // buffered discards the old outcome cleanly and delivers on the new route.
    {
        const std::size_t before = server.paths.size();
        NT_VERIFY(store.recordListen(makeTrack("LastFmStale"), 3000, {destId}) > 0);
        auto permitOld = makeScrobblePermit();
        scrobbler.configureWithPermit(permitOld, true, true, "key-1", "sec-1",
                                      "sk-1", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), before + 1);

        revokeScrobblePermit(permitOld);
        server.releaseOne(200, "application/xml", invalidSessionXml);
        NT_WAIT(150);

        server.hold = false;
        scrobbler.setApiEndpoint(movedEndpoint);
        auto permitNew = makeScrobblePermit();
        scrobbler.configureWithPermit(permitNew, true, true, "key-1", "sec-1",
                                      "sk-2", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(destId), 0, 10000);
        NT_COMPARE(disabled.count(), 0u);
        NT_COMPARE(server.paths.back(), std::string("/2.0/moved"));
    }
}

void ListenBrainzMultiDestinationTest::pendingMarkOwedAcknowledgesOnceAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    // (a) Already-open Last.fm worker delivers a bridged + projected native
    // listen from a rolled-back markOwed batch and persists both on one HTTP 200.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;
        const Track bridgedTrack = makeTrack("BridgedLastFm");
        const Track nativeTrack = makeTrack("NativeLastFm");

        ListenHistoryStore writer(historyFile.path());
        NT_VERIFY(writer.isOpen());
        const std::int64_t bridged = writer.recordListen(bridgedTrack, 1700000188, {dst});
        const std::int64_t native = writer.recordListen(nativeTrack, 1700000199, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(dl.isOpen());
            NT_VERIFY(dl.seedLegacy(bridged, 1700000188, bridgedTrack, dst, false));
        }
        writer.setBridgedDeliveriesPath(ledgerFile.path());
        NT_COMPARE(writer.clearPending(dst), 2);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        LastFmScrobbler worker;
        worker.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
        worker.configure(true, true, "key", "secret", "session",
                         historyFile, {ledgerFile, {}, true});
        NT_COMPARE(server.paths.size(), 0u);

        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();

        worker.uploadBacklog();
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_VERIFY(server.bodies.front().find("BridgedLastFm") != std::string::npos);
        NT_VERIFY(server.bodies.front().find("NativeLastFm") != std::string::npos);

        server.releaseOne(200, "application/xml", okXml);
        NT_WAIT(250);
        NT_COMPARE(server.paths.size(), 1u);

        ListenHistoryStore recovered(historyFile.path());
        NT_VERIFY(recovered.isOpen());
        NT_VERIFY(recovered.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(recovered.pendingCount(dst), 0);
        NT_COMPARE(recovered.sentCount(dst), 2);
    }

    // (b) Already-open ListenBrainz worker delivers a bridged + projected native
    // listen from a rolled-back markOwed batch and persists both on one HTTP 200.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack("BridgedLB");
        const Track nativeTrack = makeTrack("NativeLB");

        ListenHistoryStore writer(historyFile.path());
        NT_VERIFY(writer.isOpen());
        const std::int64_t bridged = writer.recordListen(bridgedTrack, 1700000288, {dst});
        const std::int64_t native = writer.recordListen(nativeTrack, 1700000299, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(dl.isOpen());
            NT_VERIFY(dl.seedLegacy(bridged, 1700000288, bridgedTrack, dst, false));
        }
        writer.setBridgedDeliveriesPath(ledgerFile.path());
        NT_COMPARE(writer.clearPending(dst), 2);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(
            "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/lb").apiRoot;
        ListenBrainzScrobbler worker;
        worker.configure(dst, "LB", apiRoot, true, true, "tok",
                         historyFile, {ledgerFile, {}, true});
        NT_COMPARE(server.paths.size(), 0u);

        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();

        worker.uploadBacklog();
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_VERIFY(server.bodies.front().find("BridgedLB") != std::string::npos);
        NT_VERIFY(server.bodies.front().find("NativeLB") != std::string::npos);

        server.releaseOne(200, "application/json", okJson);
        NT_WAIT(250);
        NT_COMPARE(server.paths.size(), 1u);

        ListenHistoryStore recovered(historyFile.path());
        NT_VERIFY(recovered.isOpen());
        NT_VERIFY(recovered.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(recovered.pendingCount(dst), 0);
        NT_COMPARE(recovered.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::retainedHttpAcknowledgementSurvivesTemporaryLocalWriteFailure()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };

    // (a) Last.fm paused-resume settlement retains HTTP 200 across temporary
    // local SQLite refusal and commits locally on retry with zero second POST.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;
        const Track track = makeTrack("LastFmAckRetry");

        ListenHistoryStore writer(historyFile.path());
        NT_VERIFY(writer.isOpen());
        const std::int64_t id = writer.recordListen(track, 1700000188, {dst});
        NT_VERIFY(id > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(dl.isOpen());
            NT_VERIFY(dl.seedLegacy(id, 1700000188, track, dst, false));
        }

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        LastFmScrobbler worker;
        worker.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
        nt::SignalSpy failed(worker.submissionFailed);

        auto configure = [&](bool online) {
            worker.configure(true, online, "key", "secret",
                             online ? "session" : std::string(), historyFile, {ledgerFile, {}, true});
        };
        configure(true);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        configure(false);
        server.releaseOne(200, "application/xml", okXml);
        NT_WAIT(150);

        NT_VERIFY(execSql(ledgerFile.path(),
            "CREATE TRIGGER deny_lfm_ack BEFORE UPDATE OF sent ON scrobble_delivery "
            "BEGIN SELECT RAISE(ABORT, 'temporary refusal'); END"));
        configure(true);
        NT_TRY_COMPARE_WITH_TIMEOUT(failed.size(), 1u, 10000);
        NT_COMPARE(std::get<0>(failed.first()), std::string("Could not save scrobble delivery"));
        NT_COMPARE(server.paths.size(), 1u);

        NT_VERIFY(execSql(ledgerFile.path(), "DROP TRIGGER deny_lfm_ack"));
        worker.uploadBacklog();
        NT_WAIT(200);
        NT_COMPARE(server.paths.size(), 1u);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 1);
    }

    // (b) ListenBrainz paused-resume AND direct-reply settlement retain HTTP 200
    // across temporary local SQLite refusals with zero duplicate POST.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = ListenHistoryStore::ListenBrainz;
        const Track first = makeTrack("LBPausedAckRetry");
        const Track second = makeTrack("LBDirectAckRetry");

        ListenHistoryStore writer(historyFile.path());
        NT_VERIFY(writer.isOpen());
        const std::int64_t id1 = writer.recordListen(first, 1700000188, {dst});
        NT_VERIFY(id1 > 0);
        {
            ScrobbleDeliveryStore dl({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(dl.isOpen());
            NT_VERIFY(dl.seedLegacy(id1, 1700000188, first, dst, false));
        }

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(
            "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/lb").apiRoot;
        ListenBrainzScrobbler worker;
        nt::SignalSpy failed(worker.submissionFailed);

        auto configure = [&](bool online) {
            worker.configure(dst, "LB", apiRoot, true, online,
                             online ? "tok" : std::string(), historyFile, {ledgerFile, {}, true});
        };
        configure(true);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        configure(false);
        server.releaseOne(200, "application/json", okJson);
        NT_WAIT(150);

        NT_VERIFY(execSql(ledgerFile.path(),
            "CREATE TRIGGER deny_lb_ack BEFORE UPDATE OF sent ON scrobble_delivery "
            "BEGIN SELECT RAISE(ABORT, 'temporary refusal'); END"));
        configure(true);
        NT_TRY_COMPARE_WITH_TIMEOUT(failed.size(), 1u, 10000);
        NT_COMPARE(std::get<1>(failed.first()), std::string("Could not save scrobble delivery"));
        NT_COMPARE(server.paths.size(), 1u);

        NT_VERIFY(execSql(ledgerFile.path(), "DROP TRIGGER deny_lb_ack"));
        worker.uploadBacklog();
        NT_WAIT(200);
        NT_COMPARE(server.paths.size(), 1u);

        // Direct online reply hitting a temporary refusal on history.sqlite.
        NT_VERIFY(writer.recordListen(second, 1700000199, {dst}) > 0);
        worker.uploadBacklog();
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 2u);

        NT_VERIFY(execSql(historyFile.path(),
            "CREATE TRIGGER deny_hist_ack BEFORE UPDATE OF sent ON listen_deliveries "
            "BEGIN SELECT RAISE(ABORT, 'temporary history refusal'); END"));
        failed.clear();
        server.releaseOne(200, "application/json", okJson);
        NT_TRY_COMPARE_WITH_TIMEOUT(failed.size(), 1u, 10000);
        NT_COMPARE(std::get<1>(failed.first()), std::string("Could not save scrobble delivery"));
        NT_COMPARE(server.paths.size(), 2u);

        NT_VERIFY(execSql(historyFile.path(), "DROP TRIGGER deny_hist_ack"));
        worker.uploadBacklog();
        NT_WAIT(200);
        NT_COMPARE(server.paths.size(), 2u);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::aLastingLocalWriteFailureIsRetriedLessOftenAndReportedOnce()
{
    const auto check = [](const std::string &destination, auto &&configure, auto &scrobbler, auto &loop,
                          std::string_view contentType, std::string_view okBody) {
        nt::TempDir dir;
        const std::string historyPath = dir.filePathString("history.sqlite");
        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.recordListen(makeTrack("One"), 1000, {destination}) > 0);
        const auto execSql = [&](std::string_view sql) {
            auto db = muzaiten::native::SqliteDb::open(historyPath);
            return db.has_value() && db->exec(sql).has_value();
        };

        HoldingHttpServer server;
        NT_VERIFY(server.listen());
        nt::SignalSpy failed(scrobbler.submissionFailed);
        const auto pump = [&](auto &&done, int turns) {
            for (int turn = 0; turn < turns && !done(); ++turn) {
                loop.runOnce(0);
                nt::wait(10);
            }
            return done();
        };
        configure("http://127.0.0.1:" + std::to_string(server.serverPort()), StoreFixtureFile::at(historyPath));
        NT_VERIFY(pump([&] { return server.held.size() == 1; }, 500));

        // The service accepts the listen while nothing can be written here.
        NT_VERIFY(execSql("CREATE TRIGGER deny_sent BEFORE UPDATE OF sent ON listen_deliveries "
                          "BEGIN SELECT RAISE(ABORT, 'disk full'); END"));
        NT_VERIFY(execSql("CREATE TRIGGER deny_ack BEFORE INSERT ON meta "
                          "BEGIN SELECT RAISE(ABORT, 'disk full'); END"));
        server.releaseOne(200, contentType, okBody);
        NT_VERIFY(pump([&] { return failed.count() > 0; }, 500));

        int longestWaitMs = 0;
        (void)pump([&] {
            longestWaitMs = std::max(longestWaitMs, loop.nextTimeoutMs());
            return false;
        }, 100);
        NT_COMPARE(failed.count(), 1u);
        NT_VERIFY2(longestWaitMs >= 300, std::to_string(longestWaitMs));

        // Once writing works again the listen is settled and not sent twice.
        NT_VERIFY(execSql("DROP TRIGGER deny_sent"));
        NT_VERIFY(execSql("DROP TRIGGER deny_ack"));
        NT_VERIFY(pump([&] { return store.pendingCount(destination) == 0; }, 500));
        NT_COMPARE(server.bodies.size(), 1u);
    };

    {
        muzaiten::native::EventLoop loop;
        ListenBrainzScrobbler scrobbler(&loop);
        check(ListenHistoryStore::ListenBrainz, [&](const std::string &root, const StoreFile &history) {
            scrobbler.configure(ListenHistoryStore::ListenBrainz, "Server", root, true, true, "token", history);
        }, scrobbler, loop, "application/json", R"({"status":"ok"})");
    }
    {
        muzaiten::native::EventLoop loop;
        LastFmScrobbler scrobbler(&loop);
        check(ListenHistoryStore::LastFm, [&](const std::string &root, const StoreFile &history) {
            scrobbler.setApiEndpoint(root + "/2.0/");
            scrobbler.configure(true, true, "key", "secret", "session", history);
        }, scrobbler, loop, "application/xml",
           R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)");
    }
}

void ListenBrainzMultiDestinationTest::credentialPendingAndRetryPreserveInFlightAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    // (a) Last.fm preserves in-flight across offline + Busy (credentialPending)
    // and across explicit retry on the matching route with zero duplicate POST.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;
        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.recordListen(makeTrack("LfmBusy"), 1000, {dst}) > 0);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        LastFmScrobbler worker;
        worker.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");

        auto p1 = makeScrobblePermit();
        worker.configureWithPermit(p1, true, true, "key", "sec",
                                   "sk", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);

        // Simulate disconnect invalidation + offline toggle + online while Busy.
        revokeScrobblePermit(p1);
        auto p2 = makeScrobblePermit();
        worker.configureWithPermit(p2, true, false, "key", "sec",
                                   std::string(), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        worker.configureWithPermit(p2, true, true, "key", "sec",
                                   std::string(), historyFile, {}, /*preserveSameRouteInFlight=*/true,
                                   /*credentialPending=*/true);
        server.releaseOne(200, "application/xml", okXml);
        NT_WAIT(150);
        NT_COMPARE(store.pendingCount(dst), 1);

        // Restore surviving route: settles retained HTTP 200 with zero second POST.
        revokeScrobblePermit(p2);
        auto p3 = makeScrobblePermit();
        worker.configureWithPermit(p3, true, true, "key", "sec",
                                   "sk", historyFile, {}, /*preserveSameRouteInFlight=*/true);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);

        // Explicit retry while a POST is still held must not duplicate.
        NT_VERIFY(store.recordListen(makeTrack("LfmRetry"), 2000, {dst}) > 0);
        worker.uploadBacklog();
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 2u);

        revokeScrobblePermit(p3);
        auto p4 = makeScrobblePermit();
        worker.configureWithPermit(p4, true, true, "key", "sec",
                                   "sk", historyFile, {}, /*preserveSameRouteInFlight=*/true);
        NT_WAIT(200);
        NT_COMPARE(server.paths.size(), 2u);

        server.releaseOne(200, "application/xml", okXml);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        NT_COMPARE(server.paths.size(), 2u);
    }

    // (b) ListenBrainz preserves in-flight across offline + Busy (credentialPending)
    // and explicit retry on the matching route with zero duplicate POST.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const std::string dst = ListenHistoryStore::ListenBrainz;
        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.recordListen(makeTrack("LbBusy"), 1000, {dst}) > 0);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(
            "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/lb").apiRoot;
        ListenBrainzScrobbler worker;

        auto p1 = makeScrobblePermit();
        worker.configureWithPermit(p1, dst, "LB", apiRoot, true, true,
                                   "tok", historyFile);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);

        revokeScrobblePermit(p1);
        auto p2 = makeScrobblePermit();
        worker.configureWithPermit(p2, dst, "LB", apiRoot, true, false,
                                   std::string(), historyFile, {}, /*preserveSameRouteInFlight=*/true);
        worker.configureWithPermit(p2, dst, "LB", apiRoot, true, true,
                                   std::string(), historyFile, {}, /*preserveSameRouteInFlight=*/true,
                                   /*credentialPending=*/true);
        server.releaseOne(200, "application/json", okJson);
        NT_WAIT(150);
        NT_COMPARE(store.pendingCount(dst), 1);

        revokeScrobblePermit(p2);
        auto p3 = makeScrobblePermit();
        worker.configureWithPermit(p3, dst, "LB", apiRoot, true, true,
                                   "tok", historyFile, {}, /*preserveSameRouteInFlight=*/true);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);
    }
}

void ListenBrainzMultiDestinationTest::clearPendingWhilePostInFlightDoesNotStallSubsequentListens()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    // (a) Native clearPending while POST is in flight on both Last.fm and
    // ListenBrainz clears the canceled acknowledgement and drains subsequent listens.
    for (const bool lastfm : {false, true}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        nt::SignalSpy fmFail(fm.submissionFailed);
        nt::SignalSpy lbFail(lb.submissionFailed);

        NT_VERIFY(store.recordListen(makeTrack("ClearedInFlight"), 1001, {dst}) > 0);
        if (lastfm) {
            fm.setApiEndpoint(baseUrl + "/2.0/");
            fm.configure(true, true, "key", "secret", "session",
                         historyFile);
        } else {
            lb.configure(dst, "LB", ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, "tok", historyFile);
        }

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);
        NT_COMPARE(store.clearPending(dst), 1);
        NT_VERIFY(store.recordListen(makeTrack("SubsequentAfterClear"), 1002, {dst}) > 0);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2u, 10000);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_VERIFY(server.bodies.back().find("SubsequentAfterClear") != std::string::npos);
        NT_COMPARE(lastfm ? fmFail.count() : lbFail.count(), 0u);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        NT_COMPARE(store.sentCount(dst), 1);
        NT_COMPARE(lastfm ? fmFail.count() : lbFail.count(), 0u);
    }

    // (b) Bridged clearPending (ready=0) while POST is in flight also settles
    // cleanly and drains subsequent listens.
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack("ClearedBridged");

        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        const std::int64_t bridgedId = store.recordListen(bridgedTrack, 2001, {dst});
        NT_VERIFY(bridgedId > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridgedId, 2001, bridgedTrack, dst, false));
        }
        NT_VERIFY(store.bindBridgedDeliveries(ledgerFile.path()));

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(
            "http://127.0.0.1:" + std::to_string(server.serverPort())).apiRoot;
        ListenBrainzScrobbler lb;
        nt::SignalSpy lbFail(lb.submissionFailed);
        lb.configure(dst, "LB", apiRoot, true, true, "tok",
                     historyFile, {ledgerFile, {}, true});

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(store.clearPending(dst), 1);
        NT_VERIFY(store.recordListen(makeTrack("SubsequentBridged"), 2002, {dst}) > 0);

        server.releaseOne(200, "application/json", okJson);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2u, 10000);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_VERIFY(server.bodies.back().find("SubsequentBridged") != std::string::npos);

        server.releaseOne(200, "application/json", okJson);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        NT_COMPARE(lbFail.count(), 0u);
    }
}

void ListenBrainzMultiDestinationTest::bridgedRaiseIgnoreTriggerRetainsHttp200WithoutReposting()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };

    for (const bool lastfm : {false, true}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
        const Track track = makeTrack(lastfm ? "BridgedIgnoreFm" : "BridgedIgnoreLb");

        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        const std::int64_t id = store.recordListen(track, 1700000300, {dst});
        NT_VERIFY(id > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(id, 1700000300, track, dst, false));
        }

        NT_VERIFY(execSql(ledgerFile.path(),
            "CREATE TRIGGER skip_sent BEFORE UPDATE OF sent ON scrobble_delivery "
            "BEGIN SELECT RAISE(IGNORE); END"));

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        nt::SignalSpy fmFail(fm.submissionFailed);
        nt::SignalSpy fmAck(fm.backlogProcessed);
        nt::SignalSpy lbFail(lb.submissionFailed);
        nt::SignalSpy lbAck(lb.backlogProcessed);

        if (lastfm) {
            fm.setApiEndpoint(baseUrl + "/2.0/");
            fm.configure(true, true, "key", "secret", "session",
                         historyFile, {ledgerFile, {}, true});
        } else {
            lb.configure(dst, "LB", ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, "tok", historyFile, {ledgerFile, {}, true});
        }

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmFail.count() : lbFail.count(), 1u, 10000);
        NT_WAIT(200);
        NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 0u);
        NT_COMPARE(server.paths.size(), 1u);

        NT_VERIFY(execSql(ledgerFile.path(), "DROP TRIGGER skip_sent"));
        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1u, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 1);
    }
}

void ListenBrainzMultiDestinationTest::confirmedOfflineDisconnectRetiresInFlightFailureAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string invalidSessionXml =
        R"(<lfm status="failed"><error code="9">Invalid session key</error></lfm>)";
    const std::string okJson = R"({"status":"ok"})";
    const std::string rejectedJson = R"({"code":401,"error":"old credential"})";

    for (const bool failureBeforeDisconnect : {false, true}) {
        // (a) ListenBrainz confirmed offline disconnect retires old submission
        // and held 401 even when reconnected with the exact same token.
        {
            nt::TempDir dir;
            NT_VERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
            const std::string dst = ListenHistoryStore::ListenBrainz;
            ListenHistoryStore store(historyFile.path());
            NT_VERIFY(store.isOpen());
            NT_VERIFY(store.recordListen(makeTrack("LbOfflineDisconnect"), 1001, {dst}) > 0);

            HoldingHttpServer server;
            NT_VERIFY(server.listen(0));
            const std::string apiRoot = ListenBrainzUrl::normalizeBase(
                "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/lb").apiRoot;

            ListenBrainzScrobbler worker;
            nt::SignalSpy disabled(worker.disabledAfterFailures);

            auto p1 = makeScrobblePermit();
            worker.configureWithPermit(p1, dst, "LB", apiRoot,
                                       true, true, "same-token", historyFile);
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(server.paths.size(), 1u);

            // Go offline while request is held (temporary pause).
            worker.configureWithPermit(p1, dst, "LB", apiRoot,
                                       true, false, std::string(), historyFile, {},
                                       /*preserveSameRouteInFlight=*/true);

            if (failureBeforeDisconnect) {
                server.releaseOne(401, "application/json", rejectedJson);
                NT_WAIT(100);
            }

            // Confirmed disconnect while offline passes preserveSameRouteInFlight=false.
            revokeScrobblePermit(p1);
            auto p2 = makeScrobblePermit();
            worker.configureWithPermit(p2, dst, "LB", apiRoot,
                                       true, false, std::string(), historyFile, {},
                                       /*preserveSameRouteInFlight=*/false);

            if (!failureBeforeDisconnect) {
                server.releaseOne(401, "application/json", rejectedJson);
                NT_WAIT(100);
            }

            // Reconnect with the same token and go back online.
            revokeScrobblePermit(p2);
            auto p3 = makeScrobblePermit();
            worker.configureWithPermit(p3, dst, "LB", apiRoot,
                                       true, true, "same-token", historyFile, {},
                                       /*preserveSameRouteInFlight=*/true);

            NT_TRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2u, 10000);
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(disabled.count(), 0u);

            server.releaseOne(200, "application/json", okJson);
            NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
            NT_COMPARE(store.sentCount(dst), 1);
            NT_COMPARE(disabled.count(), 0u);
        }

        // (b) Last.fm confirmed offline disconnect retires old submission and
        // held session rejection even when reconnected with the same session key.
        {
            nt::TempDir dir;
            NT_VERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
            const std::string dst = ListenHistoryStore::LastFm;
            ListenHistoryStore store(historyFile.path());
            NT_VERIFY(store.isOpen());
            NT_VERIFY(store.recordListen(makeTrack("FmOfflineDisconnect"), 1001, {dst}) > 0);

            HoldingHttpServer server;
            NT_VERIFY(server.listen(0));

            LastFmScrobbler worker;
            worker.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
            nt::SignalSpy disabled(worker.disabledAfterFailures);

            auto p1 = makeScrobblePermit();
            worker.configureWithPermit(p1, true, true, "key", "sec",
                                       "same-sk", historyFile);
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(server.paths.size(), 1u);

            worker.configureWithPermit(p1, true, false, "key", "sec",
                                       std::string(), historyFile, {}, /*preserveSameRouteInFlight=*/true);

            if (failureBeforeDisconnect) {
                server.releaseOne(200, "application/xml", invalidSessionXml);
                NT_WAIT(100);
            }

            revokeScrobblePermit(p1);
            auto p2 = makeScrobblePermit();
            worker.configureWithPermit(p2, true, false, "key", "sec",
                                       std::string(), historyFile, {}, /*preserveSameRouteInFlight=*/false);

            if (!failureBeforeDisconnect) {
                server.releaseOne(200, "application/xml", invalidSessionXml);
                NT_WAIT(100);
            }

            revokeScrobblePermit(p2);
            auto p3 = makeScrobblePermit();
            worker.configureWithPermit(p3, true, true, "key", "sec",
                                       "same-sk", historyFile, {},
                                       /*preserveSameRouteInFlight=*/true);

            NT_TRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2u, 10000);
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(disabled.count(), 0u);

            server.releaseOne(200, "application/xml", okXml);
            NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
            NT_COMPARE(store.sentCount(dst), 1);
            NT_COMPARE(disabled.count(), 0u);
        }
    }
}

void ListenBrainzMultiDestinationTest::pendingMarkOwedReplayRaiseIgnorePreservesNativeObligationThroughSettlement()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };
    auto pendingOps = [](const std::string &dbPath) {
        int count = -1;
        if (auto db = muzaiten::native::SqliteDb::open(dbPath)) {
            if (auto q = db->prepare("SELECT COUNT(*) FROM scrobble_bridge_pending_op")) {
                if (auto r = q->step(); r && *r) count = q->columnInt(0);
            }
        }
        return count;
    };

    for (const bool lastfm : {true, false}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack("MarkOwedBridged");
        const Track nativeTrack = makeTrack("MarkOwedNative");

        ListenHistoryStore writer(historyFile.path());
        NT_VERIFY(writer.isOpen());
        const std::int64_t bridged = writer.recordListen(bridgedTrack, 1700000701, {dst});
        const std::int64_t native = writer.recordListen(nativeTrack, 1700000702, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 1700000701, bridgedTrack, dst, false));
        }
        writer.setBridgedDeliveriesPath(ledgerFile.path());
        NT_COMPARE(writer.clearPending(dst), 2);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        nt::SignalSpy fmFail(fm.submissionFailed);
        nt::SignalSpy fmAck(fm.backlogProcessed);
        nt::SignalSpy lbFail(lb.submissionFailed);
        nt::SignalSpy lbAck(lb.backlogProcessed);

        // Open the worker before the pending mark_owed intent is created.
        if (lastfm) {
            fm.setApiEndpoint(baseUrl + "/2.0/");
            fm.configure(true, true, "key", "secret", "session",
                         historyFile, {ledgerFile, {}, true});
        } else {
            lb.configure(dst, "LB", ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, "tok", historyFile, {ledgerFile, {}, true});
        }
        NT_WAIT(100);
        NT_COMPARE(server.paths.size(), 0u);

        // Leave a durable mark_owed intent with native unmaterialized in main.
        NT_VERIFY(writer.beginBatch());
        NT_COMPARE(writer.markOwed(dst, {bridged, native}), 2);
        writer.rollbackBatch();
        NT_COMPARE(pendingOps(ledgerFile.path()), 1);

        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);
        NT_VERIFY(server.bodies.front().find("MarkOwedBridged") != std::string::npos);
        NT_VERIFY(server.bodies.front().find("MarkOwedNative") != std::string::npos);

        // Suppress only the native INSERT during replay, then release HTTP 200.
        NT_VERIFY(execSql(historyFile.path(),
            "CREATE TRIGGER block_native_replay BEFORE INSERT ON listen_deliveries "
            "WHEN NEW.listen_id = " + std::to_string(native) + " BEGIN SELECT RAISE(IGNORE); END"));

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmFail.count() : lbFail.count(), 1u, 10000);
        NT_WAIT(150);
        NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 0u);
        NT_COMPARE(pendingOps(ledgerFile.path()), 1);
        NT_COMPARE(server.paths.size(), 1u);

        // Lift the trigger and retry settlement locally without re-posting.
        NT_VERIFY(execSql(historyFile.path(), "DROP TRIGGER block_native_replay"));
        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1u, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);
        NT_COMPARE(pendingOps(ledgerFile.path()), 0);
        const int reportedSent = lastfm ? std::get<0>(fmAck.first()) : std::get<1>(lbAck.first());
        NT_COMPARE(reportedSent, 2);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::mixedBatchRetainsExactDeliveredCountAcrossPartialLocalRetry()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };

    for (const bool lastfm : {false, true}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
        const Track bridgedTrack = makeTrack("MixedBridged");
        const Track nativeTrack = makeTrack("MixedNative");

        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        const std::int64_t bridged = store.recordListen(bridgedTrack, 1700000801, {dst});
        const std::int64_t native = store.recordListen(nativeTrack, 1700000802, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 1700000801, bridgedTrack, dst, false));
        }

        // Suppress only the native sent UPDATE while letting the bridged
        // delivery acknowledgement commit cleanly.
        NT_VERIFY(execSql(historyFile.path(),
            "CREATE TRIGGER skip_native_sent BEFORE UPDATE OF sent ON listen_deliveries "
            "BEGIN SELECT RAISE(IGNORE); END"));

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        nt::SignalSpy fmFail(fm.submissionFailed);
        nt::SignalSpy fmAck(fm.backlogProcessed);
        nt::SignalSpy lbFail(lb.submissionFailed);
        nt::SignalSpy lbAck(lb.backlogProcessed);

        if (lastfm) {
            fm.setApiEndpoint(baseUrl + "/2.0/");
            fm.configure(true, true, "key", "secret", "session",
                         historyFile, {ledgerFile, {}, true});
        } else {
            lb.configure(dst, "LB", ListenBrainzUrl::normalizeBase(baseUrl).apiRoot,
                         true, true, "tok", historyFile, {ledgerFile, {}, true});
        }

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);
        NT_VERIFY(server.bodies.front().find("MixedBridged") != std::string::npos);
        NT_VERIFY(server.bodies.front().find("MixedNative") != std::string::npos);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmFail.count() : lbFail.count(), 1u, 10000);
        NT_WAIT(150);
        NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 0u);
        NT_COMPARE(server.paths.size(), 1u);

        // Lift the native write refusal and retry local settlement.
        NT_VERIFY(execSql(historyFile.path(), "DROP TRIGGER skip_native_sent"));
        if (lastfm) fm.uploadBacklog();
        else lb.uploadBacklog();

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1u, 10000);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 1u);
        NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 1u);
        const int reportedSent = lastfm ? std::get<0>(fmAck.first()) : std::get<1>(lbAck.first());
        const int reportedSkipped = lastfm ? std::get<1>(fmAck.first()) : std::get<2>(lbAck.first());
        const int reportedRemaining = lastfm ? std::get<2>(fmAck.first()) : std::get<3>(lbAck.first());
        NT_COMPARE(reportedSent, 2);
        NT_COMPARE(reportedSkipped, 0);
        NT_COMPARE(reportedRemaining, 0);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::singleDestinationDisableAndReenableDoesNotDuplicatePost()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    for (const bool lastfm : {false, true}) {
        for (const bool respondWhileDisabled : {false, true}) {
            for (const bool emptyTokenOnDisable : {false, true}) {
                nt::TempDir dir;
                NT_VERIFY(dir.isValid());
                const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
                const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

                ListenHistoryStore store(historyFile.path());
                NT_VERIFY(store.isOpen());
                NT_VERIFY(store.recordListen(makeTrack("ToggleSingle"), 1700000901, {dst}) > 0);

                HoldingHttpServer server;
                NT_VERIFY(server.listen(0));
                const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
                const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

                LastFmScrobbler fm;
                ListenBrainzScrobbler lb;
                nt::SignalSpy fmAck(fm.backlogProcessed);
                nt::SignalSpy lbAck(lb.backlogProcessed);

                if (lastfm) {
                    fm.setApiEndpoint(baseUrl + "/2.0/");
                    fm.configure(true, true, "key", "sec", "sk", historyFile);
                } else {
                    lb.configure(dst, "LB", apiRoot, true, true, "tok", historyFile);
                }

                NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
                NT_COMPARE(server.paths.size(), 1u);

                // Toggle this single destination off while uploadAllowed remains true.
                if (lastfm) {
                    fm.configure(false, true, "key", "sec",
                                 emptyTokenOnDisable ? std::string() : "sk", historyFile);
                } else {
                    lb.configure(dst, "LB", apiRoot, false, true,
                                 emptyTokenOnDisable ? std::string() : "tok", historyFile);
                }

                if (respondWhileDisabled) {
                    if (lastfm) server.releaseOne(200, "application/xml", okXml);
                    else server.releaseOne(200, "application/json", okJson);
                    NT_WAIT(120);
                    // Outcome stays retained without settling while disabled.
                    NT_COMPARE(store.pendingCount(dst), 1);
                    NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 0u);
                }

                // Re-enable the same destination on the matching route.
                if (lastfm) {
                    fm.configure(true, true, "key", "sec", "sk", historyFile);
                } else {
                    lb.configure(dst, "LB", apiRoot, true, true, "tok", historyFile);
                }

                if (!respondWhileDisabled) {
                    NT_WAIT(150);
                    NT_COMPARE(server.paths.size(), 1u);
                    if (lastfm) server.releaseOne(200, "application/xml", okXml);
                    else server.releaseOne(200, "application/json", okJson);
                }

                NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
                NT_WAIT(120);
                NT_COMPARE(server.paths.size(), 1u);
                NT_COMPARE(store.sentCount(dst), 1);
                NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 1u);
            }
        }
    }
}

void ListenBrainzMultiDestinationTest::lastFmTracksAcceptedAndIgnoredDispositionsDirectlyAndAcrossLocalRetry()
{
    const std::string acceptedThenIgnoredXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="1">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string ignoredThenAcceptedXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="1">)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string allAcceptedXml =
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)";

    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };

    struct Case {
        std::string xml;
        bool blockNativeFirst;
        int expectSent;
        int expectSkipped;
    };
    const std::vector<Case> cases = {
        {acceptedThenIgnoredXml, false, 1, 1},
        {acceptedThenIgnoredXml, true, 1, 1},
        {ignoredThenAcceptedXml, true, 1, 1},
        {allAcceptedXml, true, 2, 0},
    };

    for (const Case &c : cases) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;
        const Track bridgedTrack = makeTrack("DispBridged");
        const Track nativeTrack = makeTrack("DispNative");

        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        const std::int64_t bridged = store.recordListen(bridgedTrack, 1700001001, {dst});
        const std::int64_t native = store.recordListen(nativeTrack, 1700001002, {dst});
        NT_VERIFY(bridged > 0 && native > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(bridged, 1700001001, bridgedTrack, dst, false));
        }

        if (c.blockNativeFirst) {
            NT_VERIFY(execSql(historyFile.path(),
                "CREATE TRIGGER skip_disp_native_sent BEFORE UPDATE OF sent ON listen_deliveries "
                "BEGIN SELECT RAISE(IGNORE); END"));
        }

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        LastFmScrobbler fm;
        nt::SignalSpy fmFail(fm.submissionFailed);
        nt::SignalSpy fmAck(fm.backlogProcessed);
        fm.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
        fm.configure(true, true, "key", "secret", "session",
                     historyFile, {ledgerFile, {}, true});

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);
        server.releaseOne(200, "application/xml", c.xml);

        if (c.blockNativeFirst) {
            NT_TRY_COMPARE_WITH_TIMEOUT(fmFail.count(), 1u, 10000);
            NT_WAIT(120);
            NT_COMPARE(fmAck.count(), 0u);
            NT_COMPARE(server.paths.size(), 1u);

            NT_VERIFY(execSql(historyFile.path(), "DROP TRIGGER skip_disp_native_sent"));
            fm.uploadBacklog();
        }

        NT_TRY_COMPARE_WITH_TIMEOUT(fmAck.count(), 1u, 10000);
        NT_WAIT(120);
        NT_COMPARE(server.paths.size(), 1u);
        NT_COMPARE(fmAck.count(), 1u);
        NT_COMPARE(std::get<0>(fmAck.first()), c.expectSent);
        NT_COMPARE(std::get<1>(fmAck.first()), c.expectSkipped);
        NT_COMPARE(std::get<2>(fmAck.first()), 0);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::lastFmSendsAnUnclearBatchAgainInSmallerParts()
{
    // One listen met the limit, and the only listed result does not say which one.
    const std::string unclearXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="1">)"
        R"(<scrobble><ignoredMessage code="5">Daily scrobble limit exceeded</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string unclearRefusalXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="1">)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string acceptedXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";

    for (const std::string &firstReply : {unclearXml, unclearRefusalXml}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;
        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.recordListen(makeTrack("FirstOfTwo"), 1700001001, {dst}) > 0);
        NT_VERIFY(store.recordListen(makeTrack("SecondOfTwo"), 1700001002, {dst}) > 0);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        LastFmScrobbler fm;
        nt::SignalSpy fmFail(fm.submissionFailed);
        fm.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
        fm.configure(true, true, "key", "secret", "session", historyFile);

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        server.releaseOne(200, "application/xml", firstReply);
        if (firstReply == unclearXml) {
            NT_TRY_COMPARE_WITH_TIMEOUT(fmFail.count(), 1u, 10000);
            NT_COMPARE(store.pendingCount(dst), 2);
            fm.uploadBacklog();
        }

        // Each listen then gets an answer of its own.
        for (int left = 2; left > 0; --left) {
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(store.pendingCount(dst), left);
            const std::string &body = server.bodies.back();
            NT_VERIFY((body.find("FirstOfTwo") != std::string::npos) != (body.find("SecondOfTwo") != std::string::npos));
            server.releaseOne(200, "application/xml", acceptedXml);
        }
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
        NT_COMPARE(store.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::lastFmKeepsAListenIgnoredWithoutAReason()
{
    const std::string oneReasonForTwo =
        R"(<lfm status="ok"><scrobbles accepted="0" ignored="2">)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string emptyReason =
        R"(<lfm status="ok"><scrobbles accepted="0" ignored="2">)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble><scrobble/>)"
        R"(</scrobbles></lfm>)";
    const std::string noReason = R"(<lfm status="ok"><scrobbles accepted="0" ignored="1"/></lfm>)";
    const std::string tooOld =
        R"(<lfm status="ok"><scrobbles accepted="0" ignored="1">)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string acceptedXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";

    for (const std::string &firstReply : {oneReasonForTwo, emptyReason}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const std::string dst = ListenHistoryStore::LastFm;
        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        NT_VERIFY(store.recordListen(makeTrack("WithoutReason"), 1700001001, {dst}) > 0);
        NT_VERIFY(store.recordListen(makeTrack("TooOld"), 1700001002, {dst}) > 0);

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string endpoint = "http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/";
        const auto answer = [&](const char *listen, const std::string &reply) {
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_VERIFY(server.bodies.back().find(listen) != std::string::npos);
            server.releaseOne(200, "application/xml", reply);
        };
        {
            LastFmScrobbler fm;
            nt::SignalSpy fmFail(fm.submissionFailed);
            fm.setApiEndpoint(endpoint);
            fm.configure(true, true, "key", "secret", "session", historyFile);
            answer("WithoutReason", firstReply);
            answer("WithoutReason", noReason);
            // The next listen is not held up, and the unresolved one stays.
            answer("TooOld", tooOld);
            NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 1, 10000);
            NT_COMPARE(fmFail.count(), 1u);
            NT_WAIT(200);
            NT_COMPARE(server.paths.size(), 3u);
        }
        LastFmScrobbler later;
        later.setApiEndpoint(endpoint);
        later.configure(true, true, "key", "secret", "session", historyFile);
        answer("WithoutReason", acceptedXml);
        NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
    }
}

void ListenBrainzMultiDestinationTest::lastFmDailyLimitKeepsRefusedListensPending()
{
    const std::string limitReachedXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="2">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="3">Timestamp was too old</ignoredMessage></scrobble>)"
        R"(<scrobble><ignoredMessage code="5">Daily scrobble limit exceeded</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string stillLimitedXml =
        R"(<lfm status="ok"><scrobbles accepted="0" ignored="1">)"
        R"(<scrobble><ignoredMessage code="5">Daily scrobble limit exceeded</ignoredMessage></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string acceptedXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
    const std::string dst = ListenHistoryStore::LastFm;
    ListenHistoryStore store(historyFile.path());
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.recordListen(makeTrack("UnderLimit"), 1700001001, {dst}) > 0);
    NT_VERIFY(store.recordListen(makeTrack("TooOld"), 1700001002, {dst}) > 0);
    NT_VERIFY(store.recordListen(makeTrack("OverLimit"), 1700001003, {dst}) > 0);

    HoldingHttpServer server;
    NT_VERIFY(server.listen(0));
    LastFmScrobbler fm;
    nt::SignalSpy fmFail(fm.submissionFailed);
    nt::SignalSpy fmAck(fm.backlogProcessed);
    fm.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
    fm.configure(true, true, "key", "secret", "session", historyFile);

    NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
    server.releaseOne(200, "application/xml", limitReachedXml);
    NT_TRY_COMPARE_WITH_TIMEOUT(fmAck.count(), 1u, 10000);
    NT_COMPARE(std::get<0>(fmAck.first()), 1);
    NT_COMPARE(std::get<1>(fmAck.first()), 1);
    NT_COMPARE(store.sentCount(dst), 2);
    NT_COMPARE(store.pendingCount(dst), 1);

    // The refused listen is not sent straight back into the same answer.
    NT_WAIT(200);
    NT_COMPARE(server.paths.size(), 1u);
    NT_COMPARE(fmFail.count(), 1u);

    // A reply without any accepted listen leaves the backlog alone too.
    fm.uploadBacklog();
    NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
    server.releaseOne(200, "application/xml", stillLimitedXml);
    NT_TRY_COMPARE_WITH_TIMEOUT(fmFail.count(), 2u, 10000);
    NT_WAIT(200);
    NT_COMPARE(server.paths.size(), 2u);
    NT_COMPARE(store.pendingCount(dst), 1);

    // Once the limit is over, only the refused listen is sent again.
    fm.uploadBacklog();
    NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
    NT_VERIFY(server.bodies.back().find("OverLimit") != std::string::npos);
    NT_VERIFY(server.bodies.back().find("UnderLimit") == std::string::npos);
    server.releaseOne(200, "application/xml", acceptedXml);
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
    NT_COMPARE(store.sentCount(dst), 3);
    NT_COMPARE(server.paths.size(), 3u);
}

void ListenBrainzMultiDestinationTest::permitRevokedAfterSkipSettlementPreventsPostAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    for (const bool lastfm : {false, true}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

        Track skippedTrack = makeTrack("SkippedHead");
        if (lastfm) {
            skippedTrack.durationMs = 10000;
        } else {
            skippedTrack.artistName.clear();
            skippedTrack.albumArtistName.clear();
        }
        const Track validTrack = makeTrack("ValidAfterSkip");

        ListenHistoryStore store(historyFile.path());
        NT_VERIFY(store.isOpen());
        const std::int64_t skipId = store.recordListen(skippedTrack, 1700001101, {dst});
        const std::int64_t validId = store.recordListen(validTrack, 1700001102, {dst});
        NT_VERIFY(skipId > 0 && validId > 0);
        {
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(skipId, 1700001101, skippedTrack, dst, false));
        }

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        nt::SignalSpy fmAck(fm.backlogProcessed);
        nt::SignalSpy lbAck(lb.backlogProcessed);

        auto permit1 = makeScrobblePermit();
        muzaiten::native::ScopedConnection revokeOnSkip;
        if (lastfm) {
            fm.setApiEndpoint(baseUrl + "/2.0/");
            revokeOnSkip = fm.backlogProcessed.connectScoped([permit1](int, int skipped, int) {
                if (skipped > 0) revokeScrobblePermit(permit1);
            });
            fm.configureWithPermit(permit1, true, true, "key", "sec",
                                   "sk", historyFile, {ledgerFile, {}, true});
        } else {
            revokeOnSkip = lb.backlogProcessed.connectScoped([permit1](const std::string &, int, int skipped, int) {
                if (skipped > 0) revokeScrobblePermit(permit1);
            });
            lb.configureWithPermit(permit1, dst, "LB", apiRoot, true, true,
                                   "tok", historyFile, {ledgerFile, {}, true});
        }

        // Permit revoked right after skip settlement must stop dispatch before any POST starts.
        NT_COMPARE(lastfm ? fmAck.count() : lbAck.count(), 1u);
        NT_WAIT(150);
        NT_COMPARE(server.paths.size(), 0u);
        NT_COMPARE(server.held.size(), 0u);

        // Now-playing dispatch must also respect the revoked permit at the network boundary.
        if (lastfm) fm.trackStarted(validTrack);
        else lb.trackStarted(validTrack);
        NT_WAIT(100);
        NT_COMPARE(server.paths.size(), 0u);

        {
            ListenHistoryStore mid(historyFile.path());
            NT_VERIFY(mid.isOpen());
            NT_VERIFY(mid.bindBridgedDeliveries(ledgerFile.path()));
            NT_COMPARE(mid.sentCount(dst), 1);
            NT_COMPARE(mid.pendingCount(dst), 1);
        }

        // Live-permit control: replacing with a live permit dispatches the valid listen cleanly.
        revokeOnSkip.disconnect();
        auto permit2 = makeScrobblePermit();
        if (lastfm) {
            fm.configureWithPermit(permit2, true, true, "key", "sec",
                                   "sk", historyFile, {ledgerFile, {}, true});
        } else {
            lb.configureWithPermit(permit2, dst, "LB", apiRoot, true, true,
                                   "tok", historyFile, {ledgerFile, {}, true});
        }

        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);
        NT_VERIFY(server.bodies.front().find("ValidAfterSkip") != std::string::npos);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 2u, 10000);
        NT_COMPARE(server.paths.size(), 1u);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::restartingWhileOfflineSettlesPersistedHttp200WithoutDuplicatePostAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto metaValueSql = [](const std::string &dbPath, const std::string &key) {
        std::string value;
        if (auto db = muzaiten::native::SqliteDb::open(dbPath)) {
            if (auto q = db->prepare(
                    "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key=?")) {
                q->bind(1, key);
                if (auto r = q->step(); r && *r) value = q->columnText(0);
            }
        }
        return value;
    };

    enum class Mode { RestartSameRoute, SameWorkerControl, RestartDifferentRoute };

    for (const bool lastfm : {false, true}) {
        for (const Mode mode : {Mode::RestartSameRoute, Mode::SameWorkerControl, Mode::RestartDifferentRoute}) {
            nt::TempDir dir;
            NT_VERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
            const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
            const Track bridgedTrack = makeTrack("OfflineRestartBridged");
            const Track nativeTrack = makeTrack("OfflineRestartNative");

            {
                ListenHistoryStore store(historyFile.path());
                NT_VERIFY(store.isOpen());
                const std::int64_t bridgedId = store.recordListen(bridgedTrack, 1700001201, {dst});
                const std::int64_t nativeId = store.recordListen(nativeTrack, 1700001202, {dst});
                NT_VERIFY(bridgedId > 0 && nativeId > 0);
                ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                NT_VERIFY(ledger.isOpen());
                NT_VERIFY(ledger.seedLegacy(bridgedId, 1700001201, bridgedTrack, dst, false));
            }

            HoldingHttpServer server;
            NT_VERIFY(server.listen(0));
            const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
            const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;
            const std::string ackKey = "pending-ack/" + dst;

            auto firstFm = std::make_unique<LastFmScrobbler>();
            auto firstLb = std::make_unique<ListenBrainzScrobbler>();
            nt::SignalSpy firstFmAck(firstFm->backlogProcessed);
            nt::SignalSpy firstLbAck(firstLb->backlogProcessed);

            auto p1 = makeScrobblePermit();
            if (lastfm) {
                firstFm->setApiEndpoint(baseUrl + "/2.0/");
                firstFm->configureWithPermit(p1, true, true, "key", "secret-1",
                                             "session-1", historyFile, {ledgerFile, {}, true});
            } else {
                firstLb->configureWithPermit(p1, dst, "LB", apiRoot, true, true,
                                             "token-1", historyFile, {ledgerFile, {}, true});
            }

            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(server.paths.size(), 1u);
            NT_VERIFY(server.bodies.front().find("OfflineRestartBridged") != std::string::npos);
            NT_VERIFY(server.bodies.front().find("OfflineRestartNative") != std::string::npos);

            // Transition offline before the provider's HTTP 200 arrives.
            revokeScrobblePermit(p1);
            auto pOffline = makeScrobblePermit();
            if (lastfm) {
                firstFm->configureWithPermit(pOffline, true, false, "key", "secret-1",
                                             std::string(), historyFile, {ledgerFile, {}, true},
                                             /*preserveSameRouteInFlight=*/true);
            } else {
                firstLb->configureWithPermit(pOffline, dst, "LB", apiRoot, true, false,
                                             std::string(), historyFile, {ledgerFile, {}, true},
                                             /*preserveSameRouteInFlight=*/true);
            }

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);
            NT_WAIT(150);

            // Acceptance must be durably recorded without settling delivery rows while offline
            // and without storing raw credentials in SQLite.
            const std::string storedAck = metaValueSql(ledgerFile.path(), ackKey);
            NT_VERIFY(!storedAck.empty());
            NT_VERIFY(storedAck.find("session-1") == std::string::npos);
            NT_VERIFY(storedAck.find("secret-1") == std::string::npos);
            NT_VERIFY(storedAck.find("token-1") == std::string::npos);
            NT_COMPARE(lastfm ? firstFmAck.count() : firstLbAck.count(), 0u);
            {
                ListenHistoryStore check(historyFile.path());
                NT_VERIFY(check.isOpen());
                NT_VERIFY(check.bindBridgedDeliveries(ledgerFile.path()));
                NT_COMPARE(check.pendingCount(dst), 2);
                NT_COMPARE(check.sentCount(dst), 0);
            }

            if (mode == Mode::SameWorkerControl) {
                revokeScrobblePermit(pOffline);
                auto pOnline = makeScrobblePermit();
                if (lastfm) {
                    firstFm->configureWithPermit(pOnline, true, true, "key", "secret-1",
                                                 "session-1", historyFile, {ledgerFile, {}, true},
                                                 /*preserveSameRouteInFlight=*/true);
                } else {
                    firstLb->configureWithPermit(pOnline, dst, "LB", apiRoot, true, true,
                                                 "token-1", historyFile, {ledgerFile, {}, true},
                                                 /*preserveSameRouteInFlight=*/true);
                }
                NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? firstFmAck.count() : firstLbAck.count(), 1u, 10000);
                NT_WAIT(150);
                NT_COMPARE(server.paths.size(), 1u);
                NT_COMPARE(lastfm ? std::get<0>(firstFmAck.first()) : std::get<1>(firstLbAck.first()), 2);
                NT_VERIFY(metaValueSql(ledgerFile.path(), ackKey).empty());
            } else {
                // Tear down the worker while still offline (simulating process restart).
                revokeScrobblePermit(pOffline);
                firstFm.reset();
                firstLb.reset();

                LastFmScrobbler restartedFm;
                ListenBrainzScrobbler restartedLb;
                nt::SignalSpy restartedFmAck(restartedFm.backlogProcessed);
                nt::SignalSpy restartedLbAck(restartedLb.backlogProcessed);

                // Boot offline first, then come back online.
                auto pBootOffline = makeScrobblePermit();
                if (lastfm) {
                    restartedFm.setApiEndpoint(baseUrl + "/2.0/");
                    restartedFm.configureWithPermit(pBootOffline, true, false, "key",
                                                    "secret-1", std::string(),
                                                    historyFile, {ledgerFile, {}, true});
                } else {
                    restartedLb.configureWithPermit(pBootOffline, dst, "LB", apiRoot, true, false,
                                                    std::string(), historyFile, {ledgerFile, {}, true});
                }
                NT_WAIT(100);
                NT_COMPARE(server.paths.size(), 1u);
                NT_VERIFY(!metaValueSql(ledgerFile.path(), ackKey).empty());

                revokeScrobblePermit(pBootOffline);
                auto pBootOnline = makeScrobblePermit();
                const std::string nextCred = (mode == Mode::RestartSameRoute)
                    ? (lastfm ? std::string("session-1") : std::string("token-1"))
                    : (lastfm ? std::string("session-2") : std::string("token-2"));
                if (lastfm) {
                    restartedFm.configureWithPermit(pBootOnline, true, true, "key",
                                                    "secret-1", nextCred,
                                                    historyFile, {ledgerFile, {}, true});
                } else {
                    restartedLb.configureWithPermit(pBootOnline, dst, "LB", apiRoot, true, true,
                                                    nextCred, historyFile, {ledgerFile, {}, true});
                }

                if (mode == Mode::RestartSameRoute) {
                    NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1u, 10000);
                    NT_WAIT(150);
                    NT_COMPARE(server.paths.size(), 1u);
                    NT_COMPARE(lastfm ? std::get<0>(restartedFmAck.first()) : std::get<1>(restartedLbAck.first()), 2);
                    NT_VERIFY(metaValueSql(ledgerFile.path(), ackKey).empty());
                } else {
                    NT_TRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2u, 10000);
                    NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
                    if (lastfm) server.releaseOne(200, "application/xml", okXml);
                    else server.releaseOne(200, "application/json", okJson);
                    NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1u, 10000);
                    NT_VERIFY(metaValueSql(ledgerFile.path(), ackKey).empty());
                }
            }

            ListenHistoryStore verify(historyFile.path());
            NT_VERIFY(verify.isOpen());
            NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path()));
            NT_COMPARE(verify.pendingCount(dst), 0);
            NT_COMPARE(verify.sentCount(dst), 2);
        }
    }
}

void ListenBrainzMultiDestinationTest::oldFormatSparseMarkOwedDoesNotBlockUnrelatedBridgedWorker()
{
    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
    const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
    const std::string blockedDst = ListenHistoryStore::LastFm;
    const std::string healthyDst = ListenHistoryStore::ListenBrainz;

    std::int64_t idOlderOther = 0;
    std::int64_t idBridged = 0;
    std::int64_t idNative = 0;
    {
        ListenHistoryStore seed(historyFile.path());
        NT_VERIFY(seed.isOpen());
        idOlderOther = seed.recordListen(makeTrack("OlderOtherOnly"), 1700001301, {healthyDst});
        idBridged = seed.recordListen(makeTrack("SparseBridged"), 1700001302, {blockedDst, healthyDst});
        idNative = seed.recordListen(makeTrack("SparseNative"), 1700001303, {blockedDst, healthyDst});
        NT_VERIFY(idOlderOther > 0 && idBridged > 0 && idNative > 0);
        ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(idBridged, 1700001302, makeTrack("SparseBridged"), blockedDst, false));
        NT_VERIFY(ledger.seedLegacy(idBridged, 1700001302, makeTrack("SparseBridged"), healthyDst, false));
        NT_VERIFY(seed.bindBridgedDeliveries(ledgerFile.path()));
        NT_COMPARE(seed.clearPending(blockedDst), 2);
    }

    // Seed a valid old-format 4-column sparse mark_owed selecting {idBridged, idNative}
    // for Last.fm while older unrelated idOlderOther has no obligation for Last.fm.
    NT_VERIFY(execSql(ledgerFile.path(), "DROP TABLE scrobble_bridge_pending_op"));
    NT_VERIFY(execSql(ledgerFile.path(), R"(CREATE TABLE scrobble_bridge_pending_op(
        op_id TEXT PRIMARY KEY,
        kind TEXT NOT NULL CHECK(kind IN('clear_pending','forget_destination','mark_owed')),
        destination_id TEXT NOT NULL,
        cutoff_listen_id INTEGER NOT NULL) WITHOUT ROWID)"));
    NT_VERIFY(execSql(ledgerFile.path(),
        "UPDATE scrobble_delivery SET ready = 1 WHERE generation_id='legacy-installation' "
        "AND listen_id='legacy:" + std::to_string(idBridged) + "' AND destination_id='" + blockedDst + "'"));
    NT_VERIFY(execSql(ledgerFile.path(),
        "INSERT INTO scrobble_bridge_pending_op(op_id, kind, destination_id, cutoff_listen_id) "
        "VALUES('op-old-sparse', 'mark_owed', '" + blockedDst + "', " + std::to_string(idNative) + ")"));
    for (std::int64_t memberId : {idBridged, idNative}) {
        NT_VERIFY(execSql(ledgerFile.path(),
            "INSERT INTO scrobble_bridge_pending_listen(op_id, destination_id, listen_id) "
            "VALUES('op-old-sparse', '" + blockedDst + "', " + std::to_string(memberId) + ")"));
    }

    HoldingHttpServer lbServer;
    HoldingHttpServer fmServer;
    lbServer.hold = false;
    NT_VERIFY(lbServer.listen(0));
    NT_VERIFY(fmServer.listen(0));

    LastFmScrobbler fm;
    fm.setApiEndpoint("http://127.0.0.1:" + std::to_string(fmServer.serverPort()) + "/2.0/");
    fm.configure(true, true, "key", "sec", "sk",
                 historyFile, {ledgerFile, {}, true});

    ListenBrainzScrobbler lb;
    nt::SignalSpy lbAck(lb.backlogProcessed);
    lb.configure(healthyDst, "LB",
                 ListenBrainzUrl::normalizeBase("http://127.0.0.1:" + std::to_string(lbServer.serverPort())).apiRoot,
                 true, true, "tok", historyFile, {ledgerFile, {}, true});

    // Unrelated ListenBrainz worker opens and drains all 3 listens cleanly, while
    // Last.fm keeps its ambiguous old-format sparse intent safely withheld.
    NT_TRY_COMPARE_WITH_TIMEOUT(lbAck.count(), 1u, 10000);
    NT_COMPARE(std::get<1>(lbAck.first()), 3);
    NT_WAIT(150);
    NT_COMPARE(fmServer.paths.size(), 0u);

    ListenHistoryStore verify(historyFile.path());
    NT_VERIFY(verify.isOpen());
    NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), healthyDst));
    NT_COMPARE(verify.pendingCount(healthyDst), 0);
    NT_COMPARE(verify.sentCount(healthyDst), 3);
    NT_VERIFY(!verify.bindBridgedDeliveries(ledgerFile.path(), blockedDst));
}

void ListenBrainzMultiDestinationTest::clearPendingWhileOfflineFencesHeldReplyAndRequeueAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="2" ignored="0">)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(<scrobble><ignoredMessage code="0"/></scrobble>)"
        R"(</scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto metaValueSql = [](const std::string &dbPath, bool bridged, const std::string &key) {
        std::string value;
        if (auto db = muzaiten::native::SqliteDb::open(dbPath)) {
            const char *sql = bridged
                ? "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key=?"
                : "SELECT value FROM meta WHERE key=?";
            if (auto q = db->prepare(sql)) {
                q->bind(1, key);
                if (auto r = q->step(); r && *r) value = q->columnText(0);
            }
        }
        return value;
    };

    for (const bool lastfm : {false, true}) {
        for (const bool bridged : {true, false}) {
            nt::TempDir dir;
            NT_VERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
            const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
            const ScrobbleDeliveryPath deliveryPath = bridged
                ? ScrobbleDeliveryPath{ledgerFile, {}, true}
                : ScrobbleDeliveryPath{};
            const std::string metaDbPath = bridged ? ledgerFile.path() : historyFile.path();
            const std::string ackKey = "pending-ack/" + dst;

            std::int64_t firstId = 0;
            std::int64_t secondId = 0;
            {
                ListenHistoryStore seed(historyFile.path());
                NT_VERIFY(seed.isOpen());
                const Track t1 = makeTrack("FenceTrackOne");
                const Track t2 = makeTrack("FenceTrackTwo");
                firstId = seed.recordListen(t1, 1700001401, {dst});
                secondId = seed.recordListen(t2, 1700001402, {dst});
                NT_VERIFY(firstId > 0 && secondId > 0);
                if (bridged) {
                    ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                    NT_VERIFY(ledger.isOpen());
                    NT_VERIFY(ledger.seedLegacy(firstId, 1700001401, t1, dst, false));
                }
            }

            HoldingHttpServer server;
            NT_VERIFY(server.listen(0));
            const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
            const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

            auto firstFm = std::make_unique<LastFmScrobbler>();
            auto firstLb = std::make_unique<ListenBrainzScrobbler>();
            nt::SignalSpy firstFmFail(firstFm->submissionFailed);
            nt::SignalSpy firstLbFail(firstLb->submissionFailed);

            auto p1 = makeScrobblePermit();
            if (lastfm) {
                firstFm->setApiEndpoint(baseUrl + "/2.0/");
                firstFm->configureWithPermit(p1, true, true, "key", "sec",
                                             "sk", historyFile, deliveryPath);
            } else {
                firstLb->configureWithPermit(p1, dst, "LB", apiRoot, true, true,
                                             "tok", historyFile, deliveryPath);
            }

            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(server.paths.size(), 1u);

            // Go offline while the POST reply is still held.
            revokeScrobblePermit(p1);
            auto pOffline = makeScrobblePermit();
            if (lastfm) {
                firstFm->configureWithPermit(pOffline, true, false, "key", "sec",
                                             std::string(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            } else {
                firstLb->configureWithPermit(pOffline, dst, "LB", apiRoot, true, false,
                                             std::string(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            }

            // Clear Pending runs on the writer store while offline and before the
            // provider's HTTP 200 arrives.
            {
                ListenHistoryStore writer(historyFile.path());
                NT_VERIFY(writer.isOpen());
                if (bridged) NT_VERIFY(writer.bindBridgedDeliveries(ledgerFile.path(), dst));
                NT_COMPARE(writer.clearPending(dst), 2);
            }

            // Late HTTP 200 arrives while offline: the queue-epoch fence must reject
            // recreating any pending receipt.
            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);
            NT_WAIT(150);

            NT_VERIFY(metaValueSql(metaDbPath, bridged, ackKey).empty());
            NT_COMPARE(lastfm ? firstFmFail.count() : firstLbFail.count(), 0u);

            // Explicitly requeue the exact same listen IDs and restart the worker.
            {
                ListenHistoryStore writer(historyFile.path());
                NT_VERIFY(writer.isOpen());
                if (bridged) NT_VERIFY(writer.bindBridgedDeliveries(ledgerFile.path(), dst));
                NT_COMPARE(writer.markOwed(dst, {firstId, secondId}), 2);
                NT_COMPARE(writer.pendingCount(dst), 2);
                NT_COMPARE(writer.sentCount(dst), 0);
            }

            revokeScrobblePermit(pOffline);
            firstFm.reset();
            firstLb.reset();

            LastFmScrobbler restartedFm;
            ListenBrainzScrobbler restartedLb;
            nt::SignalSpy restartedFmAck(restartedFm.backlogProcessed);
            nt::SignalSpy restartedLbAck(restartedLb.backlogProcessed);

            auto pOnline = makeScrobblePermit();
            if (lastfm) {
                restartedFm.setApiEndpoint(baseUrl + "/2.0/");
                restartedFm.configureWithPermit(pOnline, true, true, "key", "sec",
                                                "sk", historyFile, deliveryPath);
            } else {
                restartedLb.configureWithPermit(pOnline, dst, "LB", apiRoot, true, true,
                                                "tok", historyFile, deliveryPath);
            }

            // Both requeued listens must be freshly POSTed rather than settled by the stale reply.
            NT_TRY_COMPARE_WITH_TIMEOUT(server.paths.size(), 2u, 10000);
            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_VERIFY(server.bodies.back().find("FenceTrackOne") != std::string::npos);
            NT_VERIFY(server.bodies.back().find("FenceTrackTwo") != std::string::npos);

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);

            NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1u, 10000);
            ListenHistoryStore verify(historyFile.path());
            NT_VERIFY(verify.isOpen());
            if (bridged) NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
            NT_COMPARE(verify.pendingCount(dst), 0);
            NT_COMPARE(verify.sentCount(dst), 2);
        }
    }
}

void ListenBrainzMultiDestinationTest::transientReceiptWriteFailureRetriesThroughLifecycleWithoutDuplicatePost()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    auto execSql = [](const std::string &dbPath, std::string_view sql) {
        auto db = muzaiten::native::SqliteDb::open(dbPath);
        return db.has_value() && db->exec(sql).has_value();
    };

    for (const bool lastfm : {false, true}) {
        for (const bool bridged : {true, false}) {
            nt::TempDir dir;
            NT_VERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
            const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;
            const ScrobbleDeliveryPath deliveryPath = bridged
                ? ScrobbleDeliveryPath{ledgerFile, {}, true}
                : ScrobbleDeliveryPath{};
            const std::string metaDbPath = bridged ? ledgerFile.path() : historyFile.path();
            const std::string metaTable = bridged ? "scrobble_meta" : "meta";

            {
                ListenHistoryStore seed(historyFile.path());
                NT_VERIFY(seed.isOpen());
                const Track t = makeTrack("ReceiptRetryTrack");
                const std::int64_t id = seed.recordListen(t, 1700001501, {dst});
                NT_VERIFY(id > 0);
                if (bridged) {
                    ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                    NT_VERIFY(ledger.isOpen());
                    NT_VERIFY(ledger.seedLegacy(id, 1700001501, t, dst, false));
                }
            }

            HoldingHttpServer server;
            NT_VERIFY(server.listen(0));
            const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
            const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

            auto firstFm = std::make_unique<LastFmScrobbler>();
            auto firstLb = std::make_unique<ListenBrainzScrobbler>();
            nt::SignalSpy firstFmFail(firstFm->submissionFailed);
            nt::SignalSpy firstLbFail(firstLb->submissionFailed);

            auto p1 = makeScrobblePermit();
            if (lastfm) {
                firstFm->setApiEndpoint(baseUrl + "/2.0/");
                firstFm->configureWithPermit(p1, true, true, "key", "sec",
                                             "sk", historyFile, deliveryPath);
            } else {
                firstLb->configureWithPermit(p1, dst, "LB", apiRoot, true, true,
                                             "tok", historyFile, deliveryPath);
            }

            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(server.paths.size(), 1u);

            // Inject a temporary receipt-INSERT failure and transition offline.
            NT_VERIFY(execSql(metaDbPath,
                "CREATE TRIGGER fail_receipt_insert BEFORE INSERT ON " + metaTable +
                " WHEN NEW.key LIKE 'pending-ack/%' "
                "BEGIN SELECT RAISE(ABORT, 'injected receipt write failure'); END"));

            revokeScrobblePermit(p1);
            auto pOffline = makeScrobblePermit();
            if (lastfm) {
                firstFm->configureWithPermit(pOffline, true, false, "key", "sec",
                                             std::string(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            } else {
                firstLb->configureWithPermit(pOffline, dst, "LB", apiRoot, true, false,
                                             std::string(), historyFile, deliveryPath, /*preserveSameRouteInFlight=*/true);
            }

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);

            // Receipt-write failure must be reported rather than silently discarded.
            NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? firstFmFail.count() : firstLbFail.count(), 1u, 10000);

            // Clear the transient SQLite fault and tear down immediately; the worker
            // lifecycle retry/destructor flush must persist the receipt durably.
            NT_VERIFY(execSql(metaDbPath, "DROP TRIGGER fail_receipt_insert"));
            revokeScrobblePermit(pOffline);
            firstFm.reset();
            firstLb.reset();

            // A fresh worker on the same route must settle locally with zero second POST.
            LastFmScrobbler restartedFm;
            ListenBrainzScrobbler restartedLb;
            nt::SignalSpy restartedFmAck(restartedFm.backlogProcessed);
            nt::SignalSpy restartedLbAck(restartedLb.backlogProcessed);

            auto pOnline = makeScrobblePermit();
            if (lastfm) {
                restartedFm.setApiEndpoint(baseUrl + "/2.0/");
                restartedFm.configureWithPermit(pOnline, true, true, "key", "sec",
                                                "sk", historyFile, deliveryPath);
            } else {
                restartedLb.configureWithPermit(pOnline, dst, "LB", apiRoot, true, true,
                                                "tok", historyFile, deliveryPath);
            }

            NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? restartedFmAck.count() : restartedLbAck.count(), 1u, 10000);
            NT_WAIT(150);
            NT_COMPARE(server.paths.size(), 1u);

            ListenHistoryStore verify(historyFile.path());
            NT_VERIFY(verify.isOpen());
            if (bridged) NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
            NT_COMPARE(verify.pendingCount(dst), 0);
            NT_COMPARE(verify.sentCount(dst), 1);
        }
    }
}

void ListenBrainzMultiDestinationTest::linearizedPermitRevocationAtDispatchBoundaryCoversBacklogNowPlayingAndValidateToken()
{
    // 1. Direct linearization check: revokeScrobblePermit() must wait for any
    //    in-flight dispatch critical section and block every subsequent dispatch.
    {
        auto permit = makeScrobblePermit();
        std::counting_semaphore<> enteredDispatch(0);
        std::counting_semaphore<> releaseDispatch(0);
        std::atomic<bool> revokeReturned{false};
        std::thread dispatchThread;
        std::thread revokeThread;
        const auto joinAll = nt::makeScopeGuard([&] {
            releaseDispatch.release(2);
            if (dispatchThread.joinable()) dispatchThread.join();
            if (revokeThread.joinable()) revokeThread.join();
        });

        bool firstRan = false;
        dispatchThread = std::thread([&] {
            scrobbleDispatchIfCurrent(permit, [&] {
                firstRan = true;
                enteredDispatch.release();
                (void)releaseDispatch.try_acquire_for(std::chrono::milliseconds(5000));
            });
        });
        NT_VERIFY(enteredDispatch.try_acquire_for(std::chrono::milliseconds(5000)));

        revokeThread = std::thread([&] {
            revokeScrobblePermit(permit);
            revokeReturned.store(true, std::memory_order_release);
        });
        NT_WAIT(50);
        // Revocation cannot complete until the in-flight dispatch section finishes.
        NT_VERIFY(!revokeReturned.load(std::memory_order_acquire));

        releaseDispatch.release();
        dispatchThread.join();
        revokeThread.join();
        NT_VERIFY(firstRan);
        NT_VERIFY(revokeReturned.load(std::memory_order_acquire));
        NT_VERIFY(!scrobbleCurrent(permit));

        bool secondRan = false;
        NT_VERIFY(!scrobbleDispatchIfCurrent(permit, [&] { secondRan = true; }));
        NT_VERIFY(!secondRan);
    }

    // 2. ListenBrainz validateToken respects its independent credential permit
    //    at the HTTP GET dispatch boundary.
    {
        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(
            "http://127.0.0.1:" + std::to_string(server.serverPort())).apiRoot;

        ListenBrainzScrobbler scrobbler;
        nt::SignalSpy validated(scrobbler.tokenValidated);

        auto revokedPermit = makeScrobblePermit();
        revokeScrobblePermit(revokedPermit);
        scrobbler.validateToken(ListenHistoryStore::ListenBrainz, 1, apiRoot, "tok", revokedPermit);
        NT_WAIT(120);
        NT_COMPARE(server.getPaths.size(), 0u);
        NT_COMPARE(server.held.size(), 0u);
        NT_COMPARE(validated.count(), 0u);

        auto livePermit = makeScrobblePermit();
        scrobbler.validateToken(ListenHistoryStore::ListenBrainz, 2, apiRoot, "tok", livePermit);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.getPaths.size(), 1u);
        server.releaseOne(200, "application/json", R"({"valid":true,"user_name":"alice"})");
        NT_TRY_COMPARE_WITH_TIMEOUT(validated.count(), 1u, 10000);
        const auto result = std::get<2>(validated.first());
        NT_COMPARE(result.outcome, ScrobbleTestResult::Outcome::Accepted);
        NT_COMPARE(result.userName, std::string("alice"));
    }
}

void ListenBrainzMultiDestinationTest::bridgedEpochDriftDoesNotRepostFreshNativeListensAcrossBothScrobblers()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    enum class DriftKind { InterruptedBridgeOnlyClear, SelectedClearThenLegacyReopen };

    for (const bool lastfm : {false, true}) {
        for (const DriftKind drift : {DriftKind::InterruptedBridgeOnlyClear, DriftKind::SelectedClearThenLegacyReopen}) {
            nt::TempDir dir;
            NT_VERIFY(dir.isValid());
            const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
            const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
            const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

            {
                ListenHistoryStore seed(historyFile.path());
                NT_VERIFY(seed.isOpen());
                const Track bridgedTrack = makeTrack("DriftBridgedOld");
                const std::int64_t bridgedId = seed.recordListen(bridgedTrack, 1700001601, {dst});
                NT_VERIFY(bridgedId > 0);
                {
                    ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                    NT_VERIFY(ledger.isOpen());
                    NT_VERIFY(ledger.seedLegacy(bridgedId, 1700001601, bridgedTrack, dst, false));
                }

                if (drift == DriftKind::InterruptedBridgeOnlyClear) {
                    // Only the bridged row is pending (cutoffListenId == 0), so
                    // clearPending commits adopted deliveryEpoch=1 without writing a
                    // pending op, while rolling back main leaves legacyEpoch=0.
                    NT_VERIFY(seed.bindBridgedDeliveries(ledgerFile.path(), dst));
                    NT_VERIFY(seed.beginBatch());
                    NT_COMPARE(seed.clearPending(dst), 1);
                    seed.rollbackBatch();
                } else {
                    // A selected-history clear bumps deliveryEpoch=1 in delivery.sqlite
                    // independently of history.sqlite's legacyEpoch=0.
                    ScrobbleDeliveryStore selected({ledgerFile, "gen-selected-1", true});
                    NT_VERIFY(selected.isOpen());
                    NT_COMPARE(selected.clearPending(dst), 1);
                }

                // Verify the exact asymmetric epoch state: deliveryEpoch=1, legacyEpoch=0.
                ScrobbleDeliveryStore checkLedger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
                NT_VERIFY(checkLedger.isOpen());
                const auto delEpoch = checkLedger.queueEpoch(dst);
                NT_VERIFY(delEpoch.has_value());
                NT_COMPARE(*delEpoch, std::int64_t(1));
                const auto legEpoch = seed.queueEpoch(dst);
                NT_VERIFY(legEpoch.has_value());
                NT_COMPARE(*legEpoch, std::int64_t(0));

                // Record a fresh native listen after the clear.
                const std::int64_t freshId = seed.recordListen(makeTrack("DriftFreshNative"), 1700001602, {dst});
                NT_VERIFY(freshId > 0);
            }

            HoldingHttpServer server;
            NT_VERIFY(server.listen(0));
            const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
            const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

            LastFmScrobbler fm;
            ListenBrainzScrobbler lb;
            nt::SignalSpy fmAck(fm.backlogProcessed);
            nt::SignalSpy lbAck(lb.backlogProcessed);

            auto permit = makeScrobblePermit();
            if (lastfm) {
                fm.setApiEndpoint(baseUrl + "/2.0/");
                fm.configureWithPermit(permit, true, true, "key", "sec",
                                       "sk", historyFile, {ledgerFile, {}, true});
            } else {
                lb.configureWithPermit(permit, dst, "LB", apiRoot, true, true,
                                       "tok", historyFile, {ledgerFile, {}, true});
            }

            NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
            NT_COMPARE(server.paths.size(), 1u);
            NT_VERIFY(server.bodies.front().find("DriftFreshNative") != std::string::npos);

            if (lastfm) server.releaseOne(200, "application/xml", okXml);
            else server.releaseOne(200, "application/json", okJson);

            NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 1u, 10000);
            NT_WAIT(150);
            // Must settle in exactly one POST with zero stale-epoch repost loop.
            NT_COMPARE(server.paths.size(), 1u);

            ListenHistoryStore verify(historyFile.path());
            NT_VERIFY(verify.isOpen());
            NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
            NT_COMPARE(verify.pendingCount(dst), 0);
            NT_COMPARE(verify.sentCount(dst), 1);
        }
    }
}

void ListenBrainzMultiDestinationTest::coherentBacklogReadNeverSendsFreshObligationUnderStaleEpoch()
{
    const std::string okXml =
        R"(<lfm status="ok"><scrobbles accepted="1" ignored="0"><scrobble><ignoredMessage code="0"/></scrobble></scrobbles></lfm>)";
    const std::string okJson = R"({"status":"ok"})";

    for (const bool lastfm : {false, true}) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
        const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
        const std::string dst = lastfm ? ListenHistoryStore::LastFm : ListenHistoryStore::ListenBrainz;

        Track skippedTrack = makeTrack("CoherentSkipHead");
        if (lastfm) {
            skippedTrack.durationMs = 10000;
        } else {
            skippedTrack.artistName.clear();
            skippedTrack.albumArtistName.clear();
        }
        const Track oldValidTrack = makeTrack("CoherentOldValid");
        const Track freshPostClearTrack = makeTrack("CoherentFreshAfterClear");

        std::int64_t skipId = 0;
        std::int64_t oldValidId = 0;
        {
            ListenHistoryStore seed(historyFile.path());
            NT_VERIFY(seed.isOpen());
            skipId = seed.recordListen(skippedTrack, 1700001701, {dst});
            oldValidId = seed.recordListen(oldValidTrack, 1700001702, {dst});
            NT_VERIFY(skipId > 0 && oldValidId > 0);
            ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
            NT_VERIFY(ledger.isOpen());
            NT_VERIFY(ledger.seedLegacy(skipId, 1700001701, skippedTrack, dst, false));
        }

        HoldingHttpServer server;
        NT_VERIFY(server.listen(0));
        const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
        const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

        LastFmScrobbler fm;
        ListenBrainzScrobbler lb;
        nt::SignalSpy fmAck(fm.backlogProcessed);
        nt::SignalSpy lbAck(lb.backlogProcessed);

        // Interleave Clear Pending + fresh listen right after skip settlement
        // and before HTTP POST dispatch: the worker must discard the pre-clear
        // snapshot and send a single coherent POST under the new epoch.
        bool interleaved = false;
        auto runInterleave = [&] {
            if (interleaved) return;
            interleaved = true;
            ListenHistoryStore writer(historyFile.path());
            NT_VERIFY(writer.isOpen());
            NT_VERIFY(writer.bindBridgedDeliveries(ledgerFile.path(), dst));
            NT_COMPARE(writer.clearPending(dst), 1);
            NT_VERIFY(writer.recordListen(freshPostClearTrack, 1700001703, {dst}) > 0);
        };

        auto permit = makeScrobblePermit();
        muzaiten::native::ScopedConnection interleaveConn;
        if (lastfm) {
            fm.setApiEndpoint(baseUrl + "/2.0/");
            interleaveConn = fm.backlogProcessed.connectScoped([&](int, int skipped, int) {
                if (skipped > 0) runInterleave();
            });
            fm.configureWithPermit(permit, true, true, "key", "sec",
                                   "sk", historyFile, {ledgerFile, {}, true});
        } else {
            interleaveConn = lb.backlogProcessed.connectScoped([&](const std::string &, int, int skipped, int) {
                if (skipped > 0) runInterleave();
            });
            lb.configureWithPermit(permit, dst, "LB", apiRoot, true, true,
                                   "tok", historyFile, {ledgerFile, {}, true});
        }

        NT_VERIFY(interleaved);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
        NT_COMPARE(server.paths.size(), 1u);
        NT_VERIFY(server.bodies.front().find("CoherentFreshAfterClear") != std::string::npos);
        NT_VERIFY(server.bodies.front().find("CoherentOldValid") == std::string::npos);

        if (lastfm) server.releaseOne(200, "application/xml", okXml);
        else server.releaseOne(200, "application/json", okJson);

        NT_TRY_COMPARE_WITH_TIMEOUT(lastfm ? fmAck.count() : lbAck.count(), 2u, 10000);
        NT_WAIT(150);
        // Settled on the first POST without stale-epoch discard or duplicate upload.
        NT_COMPARE(server.paths.size(), 1u);

        ListenHistoryStore verify(historyFile.path());
        NT_VERIFY(verify.isOpen());
        NT_VERIFY(verify.bindBridgedDeliveries(ledgerFile.path(), dst));
        NT_COMPARE(verify.pendingCount(dst), 0);
        NT_COMPARE(verify.sentCount(dst), 2);
    }
}

void ListenBrainzMultiDestinationTest::listenBrainzSubmissionClientVersionUsesSchemaInteger()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
    const std::string dst = ListenHistoryStore::ListenBrainz;

    ListenHistoryStore store(historyFile.path());
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.recordListen(makeTrack("SchemaVersionCheck"), 1700001801, {dst}) > 0);

    HoldingHttpServer server;
    NT_VERIFY(server.listen(0));
    const std::string baseUrl = "http://127.0.0.1:" + std::to_string(server.serverPort());
    const std::string apiRoot = ListenBrainzUrl::normalizeBase(baseUrl).apiRoot;

    ListenBrainzScrobbler lb;
    lb.configure(dst, "LB", apiRoot, true, true, "tok", historyFile);

    NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);
    const auto parsed = muzaiten::native::parseJsonObject(server.bodies.front());
    NT_VERIFY(parsed.has_value());
    const auto *payload = muzaiten::native::getArray(*parsed, "payload");
    NT_VERIFY(payload != nullptr);
    NT_COMPARE(payload->size(), 1u);
    const auto *trackMeta = muzaiten::native::getObject((*payload)[0], "track_metadata");
    NT_VERIFY(trackMeta != nullptr);
    const auto *additionalInfo = muzaiten::native::getObject(*trackMeta, "additional_info");
    NT_VERIFY(additionalInfo != nullptr);
    NT_COMPARE(muzaiten::native::getString(*additionalInfo, "media_player"), std::string("muzaiten"));
    NT_COMPARE(muzaiten::native::getString(*additionalInfo, "submission_client"), std::string("muzaiten"));
    const std::string version = muzaiten::native::getString(*additionalInfo, "submission_client_version");
    NT_COMPARE(version, std::to_string(ListenBrainzScrobbler::kPayloadSchemaVersion));
    NT_COMPARE(version, std::string("1"));
    NT_VERIFY(version.find('.') == std::string::npos);

    server.releaseOne(200, "application/json", R"({"status":"ok"})");
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
}

void ListenBrainzMultiDestinationTest::listenBrainzSubmissionHoldsOnlyWellFormedMusicBrainzIds()
{
    const std::string first = "11111111-aaaa-4bbb-8ccc-000000000001";
    const std::string second = "22222222-aaaa-4bbb-8ccc-000000000002";

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
    const std::string dst = ListenHistoryStore::ListenBrainz;
    ListenHistoryStore store(historyFile.path());
    NT_VERIFY(store.isOpen());

    Track joined = makeTrack("Joined");
    joined.musicBrainz.artistId = first + "/" + second;
    joined.musicBrainz.workId = first + "; " + second;
    joined.musicBrainz.recordingId = second;
    joined.musicBrainz.releaseId = first + ", " + second;
    Track malformed = makeTrack("Malformed");
    malformed.musicBrainz.artistId = "not an id";
    malformed.musicBrainz.workId = first + "0";
    malformed.musicBrainz.recordingId = "http://musicbrainz.org/recording/" + second + "x";
    malformed.musicBrainz.trackId = "11111111aaaa4bbb8ccc000000000001";
    NT_VERIFY(store.recordListen(joined, 1700001901, {dst}) > 0);
    NT_VERIFY(store.recordListen(malformed, 1700001902, {dst}) > 0);

    HoldingHttpServer server;
    NT_VERIFY(server.listen(0));
    ListenBrainzScrobbler lb;
    lb.configure(dst, "LB",
                 ListenBrainzUrl::normalizeBase("http://127.0.0.1:" + std::to_string(server.serverPort())).apiRoot,
                 true, true, "tok", historyFile);
    NT_TRY_COMPARE_WITH_TIMEOUT(server.held.size(), 1u, 10000);

    const auto parsed = muzaiten::native::parseJsonObject(server.bodies.front());
    NT_VERIFY(parsed.has_value());
    const auto *payload = muzaiten::native::getArray(*parsed, "payload");
    NT_VERIFY(payload != nullptr);
    NT_COMPARE(payload->size(), 2u);
    const auto infoAt = [payload](std::size_t index) {
        return *muzaiten::native::getObject(*muzaiten::native::getObject((*payload)[index], "track_metadata"),
                                            "additional_info");
    };

    const Json info = infoAt(0);
    NT_COMPARE(muzaiten::native::dumpJson(info["artist_mbids"]), "[\"" + first + "\",\"" + second + "\"]");
    NT_COMPARE(muzaiten::native::dumpJson(info["work_mbids"]), "[\"" + first + "\",\"" + second + "\"]");
    NT_COMPARE(muzaiten::native::getString(info, "recording_mbid"), second);
    NT_COMPARE(muzaiten::native::getString(info, "release_mbid"), first);

    const Json bare = infoAt(1);
    for (const char *key : {"artist_mbids", "work_mbids", "recording_mbid", "release_mbid", "track_mbid"}) {
        NT_VERIFY(muzaiten::native::findField(bare, key) == nullptr);
    }
}

void ListenBrainzMultiDestinationTest::lastFmDropsOnlyTheRefusedListenOfABatch()
{
    const std::string invalidXml =
        R"(<lfm status="failed"><error code="6">Invalid parameters</error></lfm>)";
    const auto acceptedXml = [](int count) {
        std::string xml = "<lfm status=\"ok\"><scrobbles accepted=\"" + std::to_string(count) + "\" ignored=\"0\">";
        for (int i = 0; i < count; ++i) xml += R"(<scrobble><ignoredMessage code="0"/></scrobble>)";
        return xml + "</scrobbles></lfm>";
    };
    const auto occurrences = [](std::string_view text, std::string_view needle) {
        int count = 0;
        for (auto at = text.find(needle); at != std::string_view::npos; at = text.find(needle, at + 1)) ++count;
        return count;
    };

    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
    const std::string dst = ListenHistoryStore::LastFm;
    ListenHistoryStore store(historyFile.path());
    NT_VERIFY(store.isOpen());
    constexpr int kListens = 9;
    for (int i = 0; i < kListens; ++i) {
        NT_VERIFY(store.recordListen(makeTrack(i == 3 ? "Unwelcome" : "Song" + std::to_string(i)),
                                     1700001000 + i, {dst}) > 0);
    }

    HoldingHttpServer server;
    NT_VERIFY(server.listen(0));
    LastFmScrobbler fm;
    nt::SignalSpy fmFail(fm.submissionFailed);
    nt::SignalSpy fmAck(fm.backlogProcessed);
    fm.setApiEndpoint("http://127.0.0.1:" + std::to_string(server.serverPort()) + "/2.0/");
    fm.configure(true, true, "key", "secret", "session", historyFile);

    // Answer like Last.fm until nothing is left to send.
    std::unordered_map<std::string, int> saved;
    for (int request = 0; request < 20 && store.pendingCount(dst) > 0; ++request) {
        NT_TRY_VERIFY_WITH_TIMEOUT(!server.held.empty() || store.pendingCount(dst) == 0, 10000);
        if (server.held.empty()) break;
        const std::string body = server.bodies.back();
        if (body.find("Unwelcome") != std::string::npos) {
            server.releaseOne(200, "application/xml", invalidXml);
        } else {
            for (int i = 0; i < kListens; ++i) {
                const std::string title = "Song" + std::to_string(i);
                saved[title] += occurrences(body, "=" + title);
            }
            server.releaseOne(200, "application/xml", acceptedXml(occurrences(body, "timestamp")));
        }
        NT_WAIT(50);
    }

    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(dst), 0, 10000);
    int accepted = 0;
    int skipped = 0;
    for (std::size_t i = 0; i < fmAck.count(); ++i) {
        accepted += std::get<0>(fmAck.at(i));
        skipped += std::get<1>(fmAck.at(i));
    }
    NT_COMPARE(accepted, kListens - 1);
    NT_COMPARE(skipped, 1);
    NT_COMPARE(fmFail.count(), 1u);
    for (int i = 0; i < kListens; ++i) {
        if (i != 3) NT_COMPARE(saved["Song" + std::to_string(i)], 1);
    }
}

void ListenBrainzMultiDestinationTest::oneRefusedListenDoesNotHoldUpOrDisableADestination()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");
    FakeServer server(200);
    server.refuseSubmissionsWith("Unwelcome");
    NT_VERIFY(server.listen());

    ScrobbleDestinationSet destinations;
    const std::string id = destinations.addCustom("Strict", server.apiRoot(), true);
    ListenHistoryStore store(historyPath);
    constexpr int kListens = 12;
    for (int i = 0; i < kListens; ++i) {
        const std::string title = i == 4 ? std::string("Unwelcome") : "Song" + std::to_string(i);
        NT_VERIFY(store.recordListen(makeTrack(title), 1700001000 + i, {id}) > 0);
    }

    ListenBrainzHub hub;
    nt::SignalSpy failed(hub.submissionFailed);
    nt::SignalSpy disabled(hub.disabledAfterFailures);
    hub.configure(
        destinations, [](const std::string &) { return std::string("token"); }, true, StoreFixtureFile::at(historyPath));

    // The others arrive in one go, while the refused one stays pending.
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(id), 1, 10000);
    NT_WAIT(200);
    NT_COMPARE(disabled.count(), 0u);
    NT_COMPARE(failed.count(), 1u);
    NT_COMPARE(store.sentCount(id), kListens - 1);

    // A new listen is delivered although an older one is still refused.
    NT_VERIFY(store.recordListen(makeTrack("Later"), 1700002000, {id}) > 0);
    hub.uploadBacklog(id);
    NT_TRY_COMPARE_WITH_TIMEOUT(server.timesAccepted("Later"), 1, 10000);
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(id), 1, 10000);

    // Retrying sends the refused listen again, and nothing else.
    server.refuseSubmissionsWith({});
    hub.uploadBacklog(id);
    NT_TRY_COMPARE_WITH_TIMEOUT(store.pendingCount(id), 0, 10000);
    NT_COMPARE(server.timesAccepted("Unwelcome"), 1);
    for (int i = 0; i < kListens; ++i) {
        if (i != 4) NT_COMPARE(server.timesAccepted("Song" + std::to_string(i)), 1);
    }
    NT_COMPARE(disabled.count(), 0u);

    // A rejected token still turns the destination off.
    server.setStatus(401);
    NT_VERIFY(store.recordListen(makeTrack("Unauthorized"), 1700003000, {id}) > 0);
    hub.uploadBacklog(id);
    NT_TRY_COMPARE_WITH_TIMEOUT(disabled.count(), 1u, 10000);
    NT_COMPARE(store.pendingCount(id), 1);
}

void ListenBrainzMultiDestinationTest::aServerThatRefusesEveryListenIsNotFlooded()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");
    FakeServer server(400);
    NT_VERIFY(server.listen());

    ScrobbleDestinationSet destinations;
    const std::string id = destinations.addCustom("Broken", server.apiRoot(), true);
    ListenHistoryStore store(historyPath);
    constexpr int kListens = 40;
    for (int i = 0; i < kListens; ++i) {
        NT_VERIFY(store.recordListen(makeTrack("Song" + std::to_string(i)), 1700001000 + i, {id}) > 0);
    }

    ListenBrainzHub hub;
    nt::SignalSpy failed(hub.submissionFailed);
    nt::SignalSpy disabled(hub.disabledAfterFailures);
    hub.configure(
        destinations, [](const std::string &) { return std::string("token"); }, true, StoreFixtureFile::at(historyPath));

    // 40, 20, 10, 5, 2, 1 and then two more single listens.
    NT_TRY_COMPARE_WITH_TIMEOUT(failed.count(), 3u, 10000);
    NT_WAIT(300);
    NT_COMPARE(server.submitCount(), 8);
    NT_COMPARE(disabled.count(), 0u);
    NT_COMPARE(store.pendingCount(id), kListens);
}

void ListenBrainzMultiDestinationTest::refusedListensTakeTurnsWhileNewOnesArrive()
{
    nt::TempDir dir;
    const std::string historyPath = dir.filePathString("history.sqlite");
    FakeServer server(200);
    server.refuseSubmissionsWith("Unwelcome");
    NT_VERIFY(server.listen());
    const std::string id = "c144daa3-617d-497d-82c4-f22d915aa354";
    ListenHistoryStore store(historyPath);
    NT_VERIFY(store.recordListen(makeTrack("Unwelcome one"), 1700001000, {id}) > 0);
    NT_VERIFY(store.recordListen(makeTrack("Unwelcome two"), 1700001001, {id}) > 0);
    ListenBrainzScrobbler scrobbler;
    scrobbler.configure(id, "Strict", server.apiRoot(), true, true, "token", StoreFixtureFile::at(historyPath));
    NT_TRY_COMPARE_WITH_TIMEOUT(scrobbler.m_refusedIds.size(), 2u, 10000);
    NT_WAIT(100);

    // Before its turn a refused listen is left alone.
    const auto arrive = [&](const std::string &title, int at) {
        NT_VERIFY(store.recordListen(makeTrack(title), at, {id}) > 0);
        scrobbler.drainBacklog(/*retryRefused=*/false);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.timesAccepted(title), 1, 10000);
        NT_WAIT(100);
    };
    int sent = server.submitCount();
    arrive("New one", 1700002000);
    NT_COMPARE(server.submitCount(), sent + 1);

    // In its turn it goes first and alone. Refused again, it lets the new one through.
    const auto first = scrobbler.m_refusedIds.front();
    scrobbler.m_refusedRetryAt = muzaiten::native::Deadline(0);
    sent = server.submitCount();
    arrive("New two", 1700002001);
    NT_COMPARE(server.submitCount(), sent + 2);
    NT_COMPARE(scrobbler.m_refusedIds.size(), 2u);
    NT_VERIFY(scrobbler.m_refusedIds.back() == first && !scrobbler.m_refusedRetryAt.hasExpired());

    // Once the server takes one, the other follows at once.
    server.refuseSubmissionsWith({});
    scrobbler.m_refusedRetryAt = muzaiten::native::Deadline(0);
    arrive("New three", 1700002002);
    NT_COMPARE(store.pendingCount(id), 0);
    NT_VERIFY(scrobbler.m_refusedIds.empty());
    NT_COMPARE(server.timesAccepted("Unwelcome one"), 1);
    NT_COMPARE(server.timesAccepted("Unwelcome two"), 1);

    // A refusal beyond the bound is not held, so no read grows with the backlog.
    server.refuseSubmissionsWith("Unwelcome");
    for (int i = 0; i < 200; ++i) scrobbler.m_refusedIds.push_back("held " + std::to_string(i));
    scrobbler.m_refusedRetryAt = muzaiten::native::Deadline(60'000);
    NT_VERIFY(store.recordListen(makeTrack("Unwelcome three"), 1700002003, {id}) > 0);
    sent = server.submitCount();
    for (int round = 1; round <= 2; ++round) {
        scrobbler.drainBacklog(/*retryRefused=*/false);
        NT_TRY_COMPARE_WITH_TIMEOUT(server.submitCount(), sent + round, 10000);
        NT_WAIT(100);
        NT_COMPARE(scrobbler.m_refusedIds.size(), 200u);
    }
    NT_COMPARE(server.submitCount(), sent + 2);
}

void ListenBrainzMultiDestinationTest::anUntitledSongIsSentUnderItsFileName()
{
    nt::TempDir dir;
    const StoreFile historyFile = StoreFixtureFile::at(dir.filePathString("history.sqlite"));
    const StoreFile ledgerFile = StoreFixtureFile::at(dir.filePathString("delivery.sqlite"));
    const std::string destination = ListenHistoryStore::ListenBrainz;
    Track track = makeTrack("One");
    track.title.clear();
    track.filename = "One.flac";

    ListenHistoryStore writer(historyFile.path());
    NT_VERIFY(writer.isOpen());
    const std::int64_t id = writer.recordListen(track, 1700000188, {destination});
    NT_VERIFY(id > 0);
    {
        ScrobbleDeliveryStore ledger({ledgerFile, ScrobbleDeliveryStore::legacyGeneration});
        NT_VERIFY(ledger.isOpen());
        NT_VERIFY(ledger.seedLegacy(id, 1700000188, track, destination, false));
    }

    FakeServer server(200);
    NT_VERIFY(server.listen());
    ListenBrainzScrobbler scrobbler;
    nt::SignalSpy processed(scrobbler.backlogProcessed);
    scrobbler.configure(destination, "Server", server.apiRoot(), true, true, "token", historyFile,
                        {ledgerFile, {}, true});

    NT_TRY_VERIFY_WITH_TIMEOUT(processed.count() >= 1, 10000);
    NT_COMPARE(server.submitCount(), 1);
    const auto body = muzaiten::native::parseJsonObject(server.submittedBodies().front());
    NT_VERIFY(body.has_value());
    const auto *payload = muzaiten::native::getArray(*body, "payload");
    NT_VERIFY(payload != nullptr && payload->size() == 1);
    const auto *metadata = muzaiten::native::getObject((*payload)[0], "track_metadata");
    NT_VERIFY(metadata != nullptr);
    NT_COMPARE(muzaiten::native::getString(*metadata, "track_name"), std::string("One.flac"));
}

NT_MAIN(ListenBrainzMultiDestinationTest)
