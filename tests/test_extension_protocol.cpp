#include "extensions/ExtensionProcess.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;

bool isExecutableFile(const fs::path &p)
{
    std::error_code ec;
    const auto st = fs::status(p, ec);
    if (ec || !fs::is_regular_file(st)) return false;
    return (st.permissions() & (fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec)) != fs::perms::none;
}

std::string fixturePath()
{
    if (const char *overridePath = std::getenv("MUZAITEN_EXTENSION_FIXTURE");
        overridePath && *overridePath != '\0') {
        return overridePath;
    }
    std::error_code ec;
    const fs::path p = nt::executableDir() / "../../tests/fixtures/extension_fixture.py";
    const fs::path canon = fs::weakly_canonical(p, ec);
    return ec ? p.string() : canon.string();
}

ExtensionManifest fixtureManifest(const std::string &fault, bool bidirectional)
{
    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = nj::Json::array({1});
    manifest.status.id = "example.fixture";
    manifest.status.version = "1.0";
    manifest.status.executable = bidirectional
        ? (fs::path(fixturePath()).parent_path() / "extension_session_fixture.py").string()
        : fixturePath();
    manifest.status.capabilities = {"actions", "media.resolve", "playback.report"};
    if (bidirectional) manifest.status.capabilities.push_back("connections");
    manifest.status.granted = manifest.status.capabilities;
    if (!fault.empty()) manifest.arguments = {"--fault", fault};
    return manifest;
}

struct Observations {
    int ready = 0;
    int status = 0;
    int stops = 0;
    bool crashed = false;
    std::string stopReason;
    std::vector<Async::Result<nj::Json>> replies;
};

struct Session {
    nt::TempDir directory{"muzaiten-ext-proto-"};
    ExtensionProcess process;
    std::shared_ptr<Observations> observed = std::make_shared<Observations>();

    explicit Session(const std::string &fault, bool bidirectional = false)
        : process(fixtureManifest(fault, bidirectional),
                  directory.filePath("data").string(),
                  directory.filePath("state").string(),
                  directory.filePath("cache").string())
    {
        process.becameReady = [state = observed] { ++state->ready; };
        process.notified = [state = observed](std::string, nj::Json) { ++state->status; };
        process.stopped = [state = observed](std::string reason, bool crashed) {
            ++state->stops;
            state->stopReason = std::move(reason);
            state->crashed = crashed;
        };
    }

    ExtensionProcess::Reply reply() const
    {
        return [state = observed](Async::Result<nj::Json> result) {
            state->replies.push_back(std::move(result));
        };
    }

    ~Session()
    {
        process.stop();
        [[maybe_unused]] const bool stopped = nt::waitFor([this] { return !process.running(); }, 5000);
    }
};

} // namespace

class ExtensionProtocolTest final {
public:
    NT_SUITE(ExtensionProtocolTest)
    NT_CASE(validHandshakeAndDuplicateReply)
    NT_DATA_CASE(malformedMessagesFailPendingRequests)
    NT_CASE(cancelHasOneTerminalResultAndLateReplyKeepsProcessUsable)
    NT_CASE(largeReplyToCanceledBulkRequestKeepsProcessUsable)
    NT_CASE(repliesThatArriveTogetherKeepProcessUsable)
    NT_CASE(deadlineHasOneTerminalResultAfterCancelReply)
    NT_CASE(processExitFailsPendingRequest)
    NT_DATA_CASE(helperRequestsRespectCancelAndDeadline)
    NT_DATA_CASE(helperDirectionRejectsRepeatedAndOverLimitIds)
    NT_CASE(publicReasonAndRequestErrorAllowlist)
    NT_CASE(settingsStartupDeliveryOptIn)
    NT_CASE(processGroupTeardownAndEnvHygiene)
    NT_CASE(logFrameFloodTriggersProtocolError)
    NT_CASE(foregroundPlaybackSlotReservationAndPriorityDispatch)
    NT_END_SUITE()

    void initTestCase()
{
    const std::string path = fixturePath();
    NT_VERIFY2(isExecutableFile(path), path);
}

// Claim: a valid helper completes the caller's request once, even if its reply
// is duplicated. Rejects counting duplicate replies as another completion or
// treating a recently retired identifier as an unsolicited protocol error.
    void validHandshakeAndDuplicateReply()
{
    Session session("duplicate-reply");
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.observed->ready == 1; }, 5000));
    session.process.request(42, "actions.invoke", nj::Json::object(), 2000, session.reply());
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 1; }, 5000));
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    NT_COMPARE(session.observed->replies.front().request, Async::RequestId(42));
    NT_VERIFY(session.observed->replies.front().ok());
    NT_COMPARE(nj::getString(*session.observed->replies.front().value, "kind"), std::string("enqueue"));
    NT_COMPARE(session.observed->stops, 0);
    NT_VERIFY(session.process.ready());
}

void malformedMessagesFailPendingRequests_data()
{
    nt::addRow("version", std::string("bad-version"), std::string("protocol_mismatch"));
    nt::addRow("json", std::string("bad-json"), std::string("extension_protocol_error"));
    nt::addRow("utf8", std::string("bad-utf8"), std::string("extension_protocol_error"));
    nt::addRow("oversize-valid-json", std::string("oversize-line"), std::string("extension_protocol_error"));
    nt::addRow("unsolicited-reply", std::string("unknown-reply-id"), std::string("extension_protocol_error"));
}

// Claim: invalid framing/handshake or a truly unsolicited reply terminates the
// helper and fails its pending caller once. Oversize input is valid JSON so a
// parser error cannot stand in for enforcing the line limit.
    void malformedMessagesFailPendingRequests()
{
    auto [fault, code] = nt::fetch<std::string, std::string>();
    Session session(fault);
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    session.process.request(7, "actions.invoke", nj::Json::object(), 4000, session.reply());
    NT_VERIFY(nt::waitFor([&] { return session.observed->stops == 1 && !session.process.running(); }, 5000));
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    NT_COMPARE(session.observed->replies.front().status, Async::Status::Failed);
    NT_COMPARE(session.observed->replies.front().error.code, code);
    NT_COMPARE(session.observed->stopReason, code);
    NT_VERIFY(session.observed->crashed);
    NT_VERIFY(!session.process.ready());
}

// Claim: cancellation gives one Canceled result, and its later wire reply only
// retires a slot. Rejects a second callback or killing the helper for that reply.
    void cancelHasOneTerminalResultAndLateReplyKeepsProcessUsable()
{
    Session session("late-cancel");
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(11, "actions.invoke", nj::Json{{"hold", true}}, 4000, session.reply());
    session.process.cancel(11);
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    NT_COMPARE(session.observed->replies.front().status, Async::Status::Canceled);
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 1; }, 5000));
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    session.process.request(12, "actions.invoke", nj::Json::object(), 2000, session.reply());
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 2; }, 5000));
    NT_COMPARE(session.observed->replies.size(), std::size_t{2});
    NT_COMPARE(session.observed->replies.back().request, Async::RequestId(12));
    NT_VERIFY(session.observed->replies.back().ok());
    NT_COMPARE(session.observed->stops, 0);
}

// Claim: a bulk reply that was already on its way when its request was canceled
// is dropped at its full size. Rejects ending the helper for that reply.
    void largeReplyToCanceledBulkRequestKeepsProcessUsable()
{
    Session session("late-bulk-reply");
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(11, "actions.invoke", nj::Json{{"hold", true}}, 4000, session.reply());
    session.process.cancel(11);
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    NT_COMPARE(session.observed->replies.front().status, Async::Status::Canceled);
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 1 || session.observed->stops > 0; }, 5000));
    NT_COMPARE(session.observed->stopReason, std::string());
    session.process.request(12, "actions.invoke", nj::Json::object(), 2000, session.reply());
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 2; }, 5000));
    NT_VERIFY(session.observed->replies.back().ok());
    NT_COMPARE(session.observed->stops, 0);
}

// Claim: replies within the line limit are all delivered when they arrive while
// the host is busy. Rejects counting complete replies as one oversized line.
    void repliesThatArriveTogetherKeepProcessUsable()
{
    Session session("reply-burst");
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.process.ready(); }, 5000));
    for (Async::RequestId id = 1; id <= 6; ++id)
        session.process.request(id, "media.resolve", nj::Json{{"purpose", "play"}}, 8000, session.reply());
    const fs::path written = session.directory.filePath("data") / "burst-written";
    for (int i = 0; i < 500 && !fs::exists(written); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    NT_VERIFY(fs::exists(written));
    NT_VERIFY(nt::waitFor([&] { return session.observed->replies.size() == 6; }, 5000));
    NT_COMPARE(session.observed->stopReason, std::string());
    NT_VERIFY(std::ranges::all_of(session.observed->replies, [](const auto &reply) { return reply.ok(); }));
    NT_COMPARE(session.observed->stops, 0);
}

// Claim: the caller's deadline is terminal even when the helper later replies
// to cancel. Rejects a timeout being replaced by the late error or callback.
    void deadlineHasOneTerminalResultAfterCancelReply()
{
    Session session("never-reply");
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(21, "actions.invoke", nj::Json::object(), 100, session.reply());
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 1; }, 5000));
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    NT_COMPARE(session.observed->replies.front().status, Async::Status::Failed);
    NT_COMPARE(session.observed->replies.front().error.code, std::string("timeout"));
    NT_COMPARE(session.observed->stops, 0);
    NT_VERIFY(session.process.ready());
}

// Claim: helper exit completes an outstanding resolver with a host-owned error.
// Rejects a caller left pending after a process crash.
    void processExitFailsPendingRequest()
{
    Session session("crash-on-resolve");
    NT_VERIFY(session.directory.isValid());
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.process.ready(); }, 5000));
    session.process.request(31, "media.resolve", nj::Json::object(), 4000, session.reply());
    NT_VERIFY(nt::waitFor([&] { return session.observed->stops == 1 && !session.process.running(); }, 5000));
    NT_COMPARE(session.observed->replies.size(), std::size_t{1});
    NT_COMPARE(session.observed->replies.front().error.code, std::string("extension_exited"));
    NT_COMPARE(session.observed->replies.front().status, Async::Status::Failed);
}

void helperRequestsRespectCancelAndDeadline_data()
{
    nt::addRow("helper-cancels", std::string("reverse-cancel"));
    nt::addRow("helper-deadline", std::string("reverse-timeout"));
}

// The helper receives one terminal result even if the host's asynchronous
// service completes later. Late completion must leave the pipe usable.
    void helperRequestsRespectCancelAndDeadline()
{
    const auto fault = nt::fetch<std::string>();
    Session session(fault, true);
    ExtensionProcess::IncomingReply reply;
    std::shared_ptr<ExtensionProcess::Incoming> incoming;
    session.process.requested = [&](std::string method, nj::Json, auto token, auto callback) {
        NT_COMPARE(method, std::string("connections.open"));
        if (incoming) {
            callback(nj::Json::object(), "connection_removed");
            return;
        }
        incoming = std::move(token);
        reply = std::move(callback);
    };
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 1; }, 5000));
    NT_VERIFY(incoming && !incoming->active());
    NT_VERIFY(static_cast<bool>(reply));
    reply(nj::Json::object(), {});
    // A second result for the same request makes the fixture exit. The
    // observable pipe survives through a harmless host notification.
    session.process.retireConnection({"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 1});
    NT_VERIFY(nt::waitFor([&] { return session.observed->status == 2; }, 5000));
    NT_VERIFY(session.process.ready());
    NT_COMPARE(session.observed->stops, 0);
}

void helperDirectionRejectsRepeatedAndOverLimitIds_data()
{
    nt::addRow("repeat", std::string("repeat-id"), 1);
    nt::addRow("over-limit", std::string("too-many"), 16);
}

// A malicious helper cannot reuse a request number or fill a seventeenth
// outstanding slot, regardless of how many host-origin requests are active.
    void helperDirectionRejectsRepeatedAndOverLimitIds()
{
    auto [fault, admitted] = nt::fetch<std::string, int>();
    Session session(fault, true);
    std::vector<std::shared_ptr<ExtensionProcess::Incoming>> admittedRequests;
    session.process.requested = [&](std::string, nj::Json, auto token, auto) {
        admittedRequests.push_back(std::move(token));
    };
    NT_VERIFY(session.process.start());
    NT_VERIFY(nt::waitFor([&] { return session.observed->stops == 1; }, 5000));
    NT_COMPARE(session.observed->stopReason, std::string("extension_protocol_error"));
    NT_COMPARE(admittedRequests.size(), static_cast<std::size_t>(admitted));
    for (const auto &request : admittedRequests) NT_VERIFY(!request->active());
}

    void publicReasonAndRequestErrorAllowlist()
{
    const std::vector<std::string> allowedReasons = {
        "below_floor",
        "player_declined",
        "upstream_request_failed",
        "player_js_missing",
        "player_js_unsupported",
        "challenge_solver_unavailable",
        "sig_solve_failed",
        "n_solve_failed",
        "bad_signature_cipher",
        "unexpected_response",
        "local_storage",
    };
    for (const std::string &reason : allowedReasons) {
        NT_COMPARE(ExtensionProcess::publicReason(reason), reason);
    }
    for (const std::string &rejected : {
             std::string("https://secret.invalid/token=123"),
             std::string("arbitrary_internal_error"),
             std::string("cookie=abc"),
             std::string("below_floor extra"),
             std::string(),
         }) {
        NT_VERIFY(ExtensionProcess::publicReason(rejected).empty());
    }

    for (const std::string &code : {
             std::string("po_token_unavailable"),
             std::string("sabr_error"),
             std::string("sabr_protection_blocked"),
             std::string("rendition_unavailable"),
             std::string("upstream_unavailable"),
             std::string("auth_expired"),
             std::string("needs_sign_in"),
         }) {
        NT_COMPARE(ExtensionProcess::requestError("media.resolve", nj::Json{{"code", code}}), code);
    }
    // Non-media methods do not admit media-only codes.
    NT_COMPARE(ExtensionProcess::requestError("actions.invoke", nj::Json{{"code", "po_token_unavailable"}}),
               std::string("extension_request_failed"));
    // Unrecognized / secret codes collapse to extension_request_failed.
    NT_COMPARE(ExtensionProcess::requestError("media.resolve", nj::Json{{"code", "secret_token_xyz"}}),
               std::string("extension_request_failed"));
}

// Claim: declaring helpers receive validated effective settings in the startup
// hello frame; undeclared helpers receive no settings member.
    void settingsStartupDeliveryOptIn()
{
    const fs::path prefsFixture = fs::path(fixturePath()).parent_path() / "extension_preferences_fixture.py";
    NT_VERIFY2(isExecutableFile(prefsFixture), prefsFixture.string());

    // 1. Undeclared helper receives no settings key in hello.
    {
        nt::TempDir dir("muzaiten-ext-proto-undecl-");
        NT_VERIFY(dir.isValid());
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = nj::Json::array({1});
        manifest.status.id = "example.undeclared";
        manifest.status.version = "1.0";
        manifest.status.executable = prefsFixture.string();
        manifest.arguments = {"--id", manifest.status.id, "--version", manifest.status.version};
        manifest.status.capabilities = {"actions"};
        manifest.status.granted = manifest.status.capabilities;

        ExtensionProcess process(manifest, dir.filePath("data").string(),
                                 dir.filePath("state").string(),
                                 dir.filePath("cache").string());
        auto observed = std::make_shared<Observations>();
        process.becameReady = [observed] { ++observed->ready; };
        process.notified = [observed](std::string, nj::Json) { ++observed->status; };
        NT_VERIFY(process.start());
        NT_VERIFY(nt::waitFor([&] { return observed->ready == 1; }, 5000));
        process.request(1, "actions.invoke",
                        nj::Json{{"action", "inspect-settings"}, {"input", nj::Json::object()}},
                        2000, [observed](Async::Result<nj::Json> r) { observed->replies.push_back(std::move(r)); });
        NT_VERIFY(nt::waitFor([&] { return observed->replies.size() == 1; }, 5000));
        NT_VERIFY(observed->replies.front().ok());
        const auto parsed = nj::parseJson(nj::getString(*observed->replies.front().value, "text"));
        NT_VERIFY(parsed.has_value() && parsed->is_object());
        NT_COMPARE(nj::getBool(*parsed, "has_settings", true), false);
        NT_VERIFY(nj::getValue(*parsed, "settings").is_null());
        process.stop();
        NT_VERIFY(nt::waitFor([&] { return !process.running(); }, 5000));
    }

    // 2. Declaring helper receives effective settings in hello.
    {
        nt::TempDir dir("muzaiten-ext-proto-decl-");
        NT_VERIFY(dir.isValid());
        const fs::path samplePath = fs::path(fixturePath()).parent_path() / "extension_preferences_sample.extension.json";
        ExtensionManifest manifest = ExtensionManifestReader::read(samplePath.string(), {});
        NT_VERIFY2(manifest.valid, manifest.status.message);
        manifest.status.granted = manifest.status.capabilities;

        const nj::Json supplied{
            {"prefer_high_quality", false},
            {"preferred_codec", "aac"},
            {"catalogue_page_size", 120},
            {"content_region", "JP"},
        };
        ExtensionProcess process(manifest, dir.filePath("data").string(),
                                 dir.filePath("state").string(),
                                 dir.filePath("cache").string(),
                                 std::make_shared<ExtensionDiagnostics>(), supplied);
        auto observed = std::make_shared<Observations>();
        process.becameReady = [observed] { ++observed->ready; };
        process.notified = [observed](std::string, nj::Json) { ++observed->status; };
        NT_VERIFY(process.start());
        NT_VERIFY(nt::waitFor([&] { return observed->ready == 1; }, 5000));
        process.request(2, "actions.invoke",
                        nj::Json{{"action", "inspect-settings"}, {"input", nj::Json::object()}},
                        2000, [observed](Async::Result<nj::Json> r) { observed->replies.push_back(std::move(r)); });
        NT_VERIFY(nt::waitFor([&] { return observed->replies.size() == 1; }, 5000));
        NT_VERIFY(observed->replies.front().ok());
        const auto parsed = nj::parseJson(nj::getString(*observed->replies.front().value, "text"));
        NT_VERIFY(parsed.has_value() && parsed->is_object());
        NT_COMPARE(nj::getBool(*parsed, "has_settings"), true);
        NT_COMPARE(nj::getObjectOrEmpty(*parsed, "settings"), supplied);
        process.stop();
        NT_VERIFY(nt::waitFor([&] { return !process.running(); }, 5000));
    }
}

    void processGroupTeardownAndEnvHygiene()
{
#if !defined(__unix__) && !defined(__APPLE__)
    NT_SKIP("Process-group isolation test requires POSIX");
#else
    nt::TempDir dir("muzaiten-ext-proto-pg-");
    NT_VERIFY(dir.isValid());
    const fs::path scriptPath = dir.filePath("pg_helper.py");
    static constexpr std::string_view script = R"PY(#!/usr/bin/env python3
import json, os, subprocess, sys

child = subprocess.Popen(["/bin/sleep", "30"])
for raw in sys.stdin:
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        sys.stdout.write(json.dumps({
            "v": 1, "type": "hello", "protocol_version": 1,
            "extension": {"id": "example.pg", "version": "1.0"},
            "capabilities": msg["granted"],
        }) + "\n")
        sys.stdout.flush()
    elif t == "request" and msg.get("method") == "actions.invoke":
        info = {
            "grandchild_pid": child.pid,
            "has_dbus": "DBUS_SESSION_BUS_ADDRESS" in os.environ,
            "has_display": "DISPLAY" in os.environ,
            "has_wayland": "WAYLAND_DISPLAY" in os.environ,
        }
        sys.stdout.write(json.dumps({
            "v": 1, "type": "reply", "id": msg["id"],
            "result": {"kind": "message", "text": json.dumps(info)},
        }) + "\n")
        sys.stdout.flush()
)PY";
    NT_VERIFY(nt::writeFile(scriptPath, script));
    std::error_code ec;
    fs::permissions(scriptPath, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);

    nt::ScopedEnv dbusEnv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/tmp/synthetic-sentinel-bus");
    nt::ScopedEnv displayEnv("DISPLAY", ":99");
    nt::ScopedEnv waylandEnv("WAYLAND_DISPLAY", "wayland-99");

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = nj::Json::array({1});
    manifest.status.id = "example.pg";
    manifest.status.version = "1.0";
    manifest.status.executable = scriptPath.string();
    manifest.status.capabilities = {"actions"};
    manifest.status.granted = manifest.status.capabilities;

    ExtensionProcess process(manifest, dir.filePath("data").string(),
                             dir.filePath("state").string(),
                             dir.filePath("cache").string());
    auto observed = std::make_shared<Observations>();
    process.becameReady = [observed] { ++observed->ready; };
    NT_VERIFY(process.start());
    NT_VERIFY(nt::waitFor([&] { return observed->ready == 1; }, 5000));

    process.request(1, "actions.invoke",
                    nj::Json{{"action", "probe"}, {"input", nj::Json::object()}},
                    3000, [observed](Async::Result<nj::Json> r) { observed->replies.push_back(std::move(r)); });
    NT_VERIFY(nt::waitFor([&] { return observed->replies.size() == 1; }, 5000));
    NT_VERIFY(observed->replies.front().ok());
    const auto parsedInfo = nj::parseJson(nj::getString(*observed->replies.front().value, "text"));
    NT_VERIFY(parsedInfo.has_value() && parsedInfo->is_object());
    const pid_t grandchildPid = static_cast<pid_t>(nj::getInt64(*parsedInfo, "grandchild_pid", 0));
    NT_VERIFY(grandchildPid > 0);
    NT_COMPARE(nj::getBool(*parsedInfo, "has_dbus", true), false);
    NT_COMPARE(nj::getBool(*parsedInfo, "has_display", true), false);
    NT_COMPARE(nj::getBool(*parsedInfo, "has_wayland", true), false);
    NT_COMPARE(::kill(grandchildPid, 0), 0);

    process.stop();
    NT_VERIFY(nt::waitFor([&] { return !process.running(); }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        return ::kill(grandchildPid, 0) == -1 && errno == ESRCH;
    }, 3000));
#endif
}

    void logFrameFloodTriggersProtocolError()
{
    nt::TempDir dir("muzaiten-ext-proto-flood-");
    NT_VERIFY(dir.isValid());
    const fs::path scriptPath = dir.filePath("log_flood.py");
    static constexpr std::string_view script = R"PY(#!/usr/bin/env python3
import json, sys

for raw in sys.stdin:
    msg = json.loads(raw)
    if msg.get("type") == "hello":
        sys.stdout.write(json.dumps({
            "v": 1, "type": "hello", "protocol_version": 1,
            "extension": {"id": "example.flood", "version": "1.0"},
            "capabilities": msg["granted"],
        }) + "\n")
        for _ in range(400):
            sys.stdout.write('{"v":1,"type":"log"}\n')
        sys.stdout.flush()
)PY";
    NT_VERIFY(nt::writeFile(scriptPath, script));
    std::error_code ec;
    fs::permissions(scriptPath, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = nj::Json::array({1});
    manifest.status.id = "example.flood";
    manifest.status.version = "1.0";
    manifest.status.executable = scriptPath.string();
    manifest.status.capabilities = {"actions"};
    manifest.status.granted = manifest.status.capabilities;

    ExtensionProcess process(manifest, dir.filePath("data").string(),
                             dir.filePath("state").string(),
                             dir.filePath("cache").string());
    auto observed = std::make_shared<Observations>();
    process.stopped = [observed](std::string reason, bool crashed) {
        ++observed->stops;
        observed->stopReason = std::move(reason);
        observed->crashed = crashed;
    };
    NT_VERIFY(process.start());
    NT_VERIFY(nt::waitFor([&] { return observed->stops == 1; }, 5000));
    NT_COMPARE(observed->stopReason, std::string("extension_protocol_error"));
    NT_VERIFY(observed->crashed);
}

    void foregroundPlaybackSlotReservationAndPriorityDispatch()
{
    nt::TempDir dir("muzaiten-ext-proto-prio-");
    NT_VERIFY(dir.isValid());
    const fs::path logPath = dir.filePath("wire.jsonl");
    const fs::path helloGate = dir.filePath("allow-hello");
    const fs::path releaseResolve = dir.filePath("release-resolve");
    const fs::path releaseFetches = dir.filePath("release-fetches");
    const fs::path scriptPath = dir.filePath("priority_helper.py");

    const std::string script =
        "#!/usr/bin/env python3\n"
        "import json, pathlib, sys, threading, time\n\n"
        "LOG = pathlib.Path(" + nj::Json(logPath.string()).dump() + ")\n"
        "HELLO_GATE = pathlib.Path(" + nj::Json(helloGate.string()).dump() + ")\n"
        "RELEASE_RESOLVE = pathlib.Path(" + nj::Json(releaseResolve.string()).dump() + ")\n"
        "RELEASE_FETCHES = pathlib.Path(" + nj::Json(releaseFetches.string()).dump() + ")\n"
        R"PY(LOCK = threading.Lock()

def write_msg(obj):
    with LOCK:
        sys.stdout.write(json.dumps(obj) + "\n")
        sys.stdout.flush()

def log_event(obj):
    with LOCK:
        with LOG.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(obj) + "\n")

held_fetches = []
held_resolves = []

def release_watcher():
    while True:
        time.sleep(0.01)
        if RELEASE_RESOLVE.exists():
            with LOCK:
                items = list(held_resolves)
                held_resolves.clear()
            for req_id in items:
                write_msg({"v": 1, "type": "reply", "id": req_id, "result": {"ok": True}})
        if RELEASE_FETCHES.exists():
            with LOCK:
                items = list(held_fetches)
                held_fetches.clear()
            for req_id in items:
                write_msg({"v": 1, "type": "reply", "id": req_id, "result": {"ok": True}})

threading.Thread(target=release_watcher, daemon=True).start()

for raw in sys.stdin:
    msg = json.loads(raw)
    if msg.get("type") == "hello":
        while not HELLO_GATE.exists():
            time.sleep(0.01)
        write_msg({
            "v": 1, "type": "hello", "protocol_version": 1,
            "extension": {"id": "example.priority", "version": "1.0"},
            "capabilities": msg["granted"],
        })
    elif msg.get("type") == "request":
        method = msg["method"]
        params = msg.get("params") or {}
        log_event({"id": msg["id"], "method": method, "purpose": params.get("purpose", ""),
                   "tag": params.get("tag", "")})
        if method == "resource.fetch" and params.get("hold"):
            with LOCK:
                held_fetches.append(msg["id"])
        elif method == "media.resolve" and params.get("hold"):
            with LOCK:
                held_resolves.append(msg["id"])
        else:
            write_msg({"v": 1, "type": "reply", "id": msg["id"], "result": {"ok": True}})
)PY";
    NT_VERIFY(nt::writeFile(scriptPath, script));
    std::error_code ec;
    fs::permissions(scriptPath, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);

    const auto touch = [](const fs::path &p) { return nt::writeFile(p, ""); };
    const auto readLog = [&logPath]() {
        std::vector<nj::Json> rows;
        const auto text = nt::readFile(logPath);
        if (!text) return rows;
        std::size_t pos = 0;
        while (pos < text->size()) {
            const std::size_t nl = text->find('\n', pos);
            const std::size_t end = (nl == std::string::npos) ? text->size() : nl;
            const std::string_view line(text->data() + pos, end - pos);
            if (!line.empty()) {
                if (const auto parsed = nj::parseJson(line); parsed && parsed->is_object()) {
                    rows.push_back(*parsed);
                }
            }
            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        return rows;
    };

    ExtensionManifest manifest;
    manifest.valid = true;
    manifest.protocolVersions = nj::Json::array({1});
    manifest.status.id = "example.priority";
    manifest.status.version = "1.0";
    manifest.status.executable = scriptPath.string();
    manifest.status.capabilities = {"actions", "catalogue", "lease", "media.resolve", "resource.fetch"};
    manifest.status.granted = manifest.status.capabilities;

    ExtensionProcess process(manifest, dir.filePath("data").string(),
                             dir.filePath("state").string(),
                             dir.filePath("cache").string());
    auto observed = std::make_shared<Observations>();
    process.becameReady = [observed] { ++observed->ready; };
    process.stopped = [observed](std::string reason, bool crashed) {
        ++observed->stops;
        observed->stopReason = std::move(reason);
        observed->crashed = crashed;
    };
    const auto stopOnExit = nt::makeScopeGuard([&] {
        process.stop();
        [[maybe_unused]] const bool done = nt::waitFor([&] { return !process.running(); }, 5000);
    });

    // 1. Queue mixed-tier requests BEFORE hello completes and verify dispatch order:
    //    Tier 0 (foreground media.resolve, lease.release) -> Tier 1 (actions.invoke)
    //    -> Tier 2 (catalogue.detail, speculative media.resolve) -> Tier 3 (resource.fetch).
    NT_VERIFY(process.start());
    process.request(1, "resource.fetch", nj::Json{{"tag", "t3-fetch"}}, 4000,
                    [observed](auto r) { observed->replies.push_back(std::move(r)); });
    process.request(2, "catalogue.detail", nj::Json{{"tag", "t2-cat"}}, 4000,
                    [observed](auto r) { observed->replies.push_back(std::move(r)); });
    process.request(3, "media.resolve", nj::Json{{"purpose", "prefetch"}, {"tag", "t2-prefetch"}}, 4000,
                    [observed](auto r) { observed->replies.push_back(std::move(r)); });
    process.request(4, "actions.invoke", nj::Json{{"tag", "t1-action"}}, 4000,
                    [observed](auto r) { observed->replies.push_back(std::move(r)); });
    process.request(5, "media.resolve", nj::Json{{"purpose", "play"}, {"tag", "t0-play"}}, 4000,
                    [observed](auto r) { observed->replies.push_back(std::move(r)); });
    process.request(6, "lease.release", nj::Json{{"tag", "t0-lease"}}, 4000,
                    [observed](auto r) { observed->replies.push_back(std::move(r)); });

    NT_VERIFY(touch(helloGate));
    NT_VERIFY(nt::waitFor([&] { return observed->ready == 1 && observed->replies.size() == 6; }, 5000));
    const auto phase1 = readLog();
    NT_COMPARE(phase1.size(), std::size_t{6});
    NT_COMPARE(nj::getString(phase1.at(0), "tag"), std::string("t0-play"));
    NT_COMPARE(nj::getString(phase1.at(1), "tag"), std::string("t0-lease"));
    NT_COMPARE(nj::getString(phase1.at(2), "tag"), std::string("t1-action"));
    NT_COMPARE(nj::getString(phase1.at(3), "tag"), std::string("t2-cat"));
    NT_COMPARE(nj::getString(phase1.at(4), "tag"), std::string("t2-prefetch"));
    NT_COMPARE(nj::getString(phase1.at(5), "tag"), std::string("t3-fetch"));

    // 2. Unconditional 2-slot reservation with leaseSlots == 0 under a 16-item resource.fetch flood:
    //    only 14 resource.fetch are admitted; 15th and 16th fail with extension_busy;
    //    foreground media.resolve (play) and lease.release both succeed using the 2 reserved slots.
    int busyCount = 0;
    int fetchOkCount = 0;
    for (int i = 0; i < 16; ++i) {
        process.request(100 + i, "resource.fetch",
                        nj::Json{{"hold", true}, {"tag", "flood-" + std::to_string(i)}}, 4000,
                        [&](Async::Result<nj::Json> r) {
                            if (r.ok()) ++fetchOkCount;
                            else if (r.error.code == "extension_busy") ++busyCount;
                        });
    }
    NT_COMPARE(busyCount, 2);
    NT_VERIFY(nt::waitFor([&] { return readLog().size() == 6 + 14; }, 5000));

    // Also verify resource.consumed is deferred while foreground media.resolve is in flight,
    // and flushes cleanly once media.resolve completes.
    bool playDone = false;
    bool playOk = false;
    process.request(200, "media.resolve",
                    nj::Json{{"purpose", "play"}, {"hold", true}, {"tag", "fg-under-flood"}}, 4000,
                    [&](Async::Result<nj::Json> r) {
                        playDone = true;
                        playOk = r.ok();
                    });
    bool leaseDone = false;
    bool leaseOk = false;
    process.request(201, "lease.release",
                    nj::Json{{"tag", "lease-under-flood"}}, 4000,
                    [&](Async::Result<nj::Json> r) {
                        leaseDone = true;
                        leaseOk = r.ok();
                    });
    NT_VERIFY(nt::waitFor([&] { return leaseDone; }, 5000));
    NT_VERIFY(leaseOk);

    int consumedOk = 0;
    for (int i = 0; i < 3; ++i) {
        process.request(300 + i, "resource.consumed",
                        nj::Json{{"tag", "deferred-consumed-" + std::to_string(i)}}, 4000,
                        [&](Async::Result<nj::Json> r) {
                            if (r.ok()) ++consumedOk;
                        });
    }
    NT_WAIT(80);
    NT_COMPARE(playDone, false);
    NT_COMPARE(consumedOk, 0);
    for (const auto &row : readLog()) {
        NT_VERIFY(nj::getString(row, "method") != "resource.consumed");
    }

    NT_VERIFY(touch(releaseResolve));
    NT_VERIFY(nt::waitFor([&] { return playDone; }, 5000));
    NT_VERIFY(playOk);

    NT_VERIFY(touch(releaseFetches));
    NT_VERIFY(nt::waitFor([&] { return fetchOkCount == 14 && consumedOk == 3 && process.idle(); }, 5000));
    NT_COMPARE(observed->stops, 0);
}

};

NT_MAIN(ExtensionProtocolTest)
