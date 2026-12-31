#include "core/MediaRef.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionProcess.h"
#include "native/Deadline.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlaybackSessionEvent.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

extern char **environ;

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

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

std::string sessionFixturePath()
{
    return (fs::path(fixturePath()).parent_path() / "extension_session_fixture.py").string();
}

std::string cliBinaryPath()
{
    if (const char *overridePath = std::getenv("MUZAITEN_BINARY");
        overridePath && *overridePath != '\0') {
        return overridePath;
    }
    return fs::absolute(nt::executableDir() / "../muzaiten").lexically_normal().string();
}

std::string runtimeBinaryPath()
{
    if (const char *overridePath = std::getenv("MUZAITEN_RUNTIME_BINARY");
        overridePath && *overridePath != '\0') {
        return overridePath;
    }
    return fs::absolute(nt::executableDir() / "../muzaiten-runtime").lexically_normal().string();
}

bool inIsolatedTestSession()
{
    const char *home = std::getenv("HOME");
    const char *stateRoot = std::getenv("MUZAITEN_STATE_ROOT");
    return home && stateRoot
        && std::string_view(home) == "/tmp/home"
        && std::string_view(stateRoot) == "/tmp/profile";
}

struct ActionReplies {
    std::vector<Async::Result<ActionResult>> values;
};

class HostFixture {
public:
    nt::TempDir directory{"muzaiten-ext-fault-"};
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.manifestDirs = {directory.filePath("manifests").string()};
        paths.dataRoot = directory.filePath("data").string();
        paths.stateRoot = directory.filePath("state").string();
        paths.cacheRoot = directory.filePath("cache").string();
        paths.outboxPath = directory.filePath("extensions.sqlite").string();
        std::error_code ec;
        fs::create_directories(paths.manifestDirs.front(), ec);
        fs::create_directories(directory.filePath("bin"), ec);
    }

    ~HostFixture()
    {
        close();
        if (!closeSettings()) {
            nt::recordFailure(__FILE__, __LINE__, "Extension settings writer did not flush and stop");
        }
    }

    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool result) { *flushed = result; });
            ok = nt::waitFor([flushed] { return flushed->has_value(); }, 5000) && flushed->value();
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            ok = nt::waitFor([stopped] { return *stopped; }, 5000) && ok;
        }
        settings.reset();
        return ok;
    }

    fs::path executable(const std::string &id) const
    {
        return directory.filePath("bin/" + id + ".py");
    }

    fs::path extensionState(const std::string &id) const
    {
        return fs::path(paths.stateRoot) / id;
    }

    fs::path hostLogPath(const std::string &id) const
    {
        return fs::path(paths.cacheRoot) / id / "host.log";
    }

    fs::path manifestPath(const std::string &id) const
    {
        return fs::path(paths.manifestDirs.front()) / (id + ".extension.json");
    }

    bool writeManifest(const std::string &id, const std::string &fault = {})
    {
        nj::Json arguments = nj::Json::array({"--id", id});
        if (!fault.empty()) {
            arguments.push_back("--fault");
            arguments.push_back(fault);
        }
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Offline fault fixture"},
            {"version", "1.0"},
            {"executable", executable(id).string()},
            {"args", arguments},
            {"protocol_versions", nj::Json::array({1})},
            {"requires_features", nj::Json::array({"stream-transport"})},
            {"optional_features", nj::Json::array({"prefetch"})},
            {"capabilities", nj::Json::array({"actions", "media.resolve", "playback.report"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "fixture"},
                {"label", "Fixture"},
                {"placement", "extensions-menu"},
                {"input", "none"},
            }})},
        };
        return nt::writeFile(manifestPath(id), manifest.dump());
    }

    bool add(const std::string &id, const std::string &fault = {})
    {
        if (!nt::copyFile(fixturePath(), executable(id))) return false;
        std::error_code ec;
        fs::permissions(executable(id), fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        return writeManifest(id, fault);
    }

    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(directory.filePath("settings.sqlite").string());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        return nt::waitFor([this] {
            return nj::getBool(host->handleIpc("extensions-status", nj::Json::object()), "storage_ready");
        }, 5000);
    }

    bool close(std::chrono::milliseconds budget = std::chrono::milliseconds(2000))
    {
        if (!host) return true;
        auto closed = std::make_shared<bool>(false);
        host->shutdown(budget, [closed](bool) { *closed = true; });
        const bool completed = nt::waitFor([closed] { return *closed; }, 5000);
        host.reset();
        return completed;
    }

    bool approveUpdate(const std::string &id)
    {
        std::optional<bool> result;
        host->approveUpdate(id, {}, [&](bool ok, std::string) { result = ok; });
        return nt::waitFor([&] { return result.has_value(); }, 5000) && *result;
    }

    std::optional<ExtensionStatus> status(const std::string &id) const
    {
        for (const auto &value : host->extensions()) {
            if (value.id == id) return value;
        }
        return std::nullopt;
    }

    bool retained(const std::string &id, std::int64_t expected) const
    {
        const auto value = status(id);
        return value && value->outboxBacklog == expected && (expected == 0 || value->oldestUnackedMs > 0);
    }

    std::pair<Async::RequestId, std::shared_ptr<ActionReplies>> invoke(
        const std::string &id, const nj::Json &input = nj::Json::object())
    {
        auto replies = std::make_shared<ActionReplies>();
        const auto reqId = host->invokeAction(id, "fixture", input,
                                              [replies](Async::Result<ActionResult> result) {
                                                  replies->values.push_back(std::move(result));
                                              });
        return {reqId, std::move(replies)};
    }

    void recordSession(const std::string &id, const std::string &sessionSuffix = "session")
    {
        PlaybackSessionEvent event;
        event.sessionId = id + "." + sessionSuffix;
        event.trackPath = MediaRef{id, "fixture"}.toUri();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Started;
        event.atMs = nowEpochMs();
        event.reportContext = nj::Json{{"stream_id", "offline"}};
        host->recordSessionEvent(event);
        event.eventSeq = 2;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Natural;
        ++event.atMs;
        event.audibleMs = 100;
        host->recordSessionEvent(event);
    }

    std::int64_t acceptedRows(const std::string &id, bool receipts = false) const
    {
        const fs::path path = extensionState(id) / "accepted.sqlite";
        if (!nt::fileExists(path)) return 0;
        std::int64_t count = -1;
        nj::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 100;
        if (auto db = nj::SqliteDb::open(path, opts)) {
            if (auto query = db->prepare(receipts ? "SELECT COUNT(*) FROM receipts"
                                                  : "SELECT COUNT(*) FROM accepted")) {
                if (auto row = query->step(); row && *row) count = query->columnInt64(0);
            }
        }
        return count;
    }

    std::vector<std::int64_t> receiptSequences(const std::string &id) const
    {
        std::vector<std::int64_t> seqs;
        const fs::path path = extensionState(id) / "accepted.sqlite";
        if (!nt::fileExists(path)) return seqs;
        nj::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 100;
        if (auto db = nj::SqliteDb::open(path, opts)) {
            if (auto query = db->prepare("SELECT seq FROM receipts ORDER BY rowid")) {
                while (true) {
                    auto row = query->step();
                    if (!row || !*row) break;
                    seqs.push_back(query->columnInt64(0));
                }
            }
        }
        return seqs;
    }

    std::string readHostLog(const std::string &id) const
    {
        return nt::readFile(hostLogPath(id)).value_or("");
    }
};

struct CliResult {
    int exitCode = -1;
    std::string stdoutText;
    std::string stderrText;
    nj::Json json = nj::Json::object();
    bool jsonValid = false;
};

CliResult runCli(const std::string &binary,
                 const std::vector<std::pair<std::string, std::string>> &env,
                 const std::vector<std::string> &args,
                 int timeoutMs = 15000)
{
    nt::ProcessSpec spec;
    spec.executable = binary;
    spec.args = args;
    spec.inheritEnvironment = false;
    spec.env = env;
    const auto res = nt::runProcess(spec, timeoutMs);
    CliResult out;
    if (!res.error.empty() || res.timedOut || res.termSignal != 0) return out;
    out.exitCode = res.exitCode;
    out.stdoutText = res.stdoutData;
    out.stderrText = res.stderrData;
    if (const auto parsed = nj::parseJson(out.stdoutText); parsed && parsed->is_object()) {
        out.json = *parsed;
        out.jsonValid = true;
    }
    return out;
}

} // namespace

class ExtensionFaultModesTest final {
public:
    NT_SUITE(ExtensionFaultModesTest)
    NT_CASE(crashBeforeAckRedeliversUnackedAndSkipsAcked)
    NT_CASE(ackAheadIsRefusedAndChangesNothing)
    NT_CASE(threeConsecutiveCrashesBackOffAndEnterCrashed)
    NT_CASE(retryDelayIgnoresTheTimeOfDay)
    NT_CASE(hangOnShutdownCompletesWithinBudget)
    NT_CASE(helloTimeoutFailsPendingRequestAndRecordsError)
    NT_CASE(slowCancelTerminatesHelperOnCancelTimeout)
    NT_CASE(cliExtensionsListDisableBacklogAndRemoveConnection)
    NT_END_SUITE()

    void initTestCase()
{
    const std::string fp = fixturePath();
    const std::string sp = sessionFixturePath();
    NT_VERIFY2(isExecutableFile(fp), fp);
    NT_VERIFY2(isExecutableFile(sp), sp);
}

// A helper that crashes after persisting an event and before sending ack must
// receive unacknowledged events again after restart with their original
// sequence and idempotency key, while already-acknowledged events are never
// redelivered.
    void crashBeforeAckRedeliversUnackedAndSkipsAcked()
{
    HostFixture fixture;
    fixture.timing.maintenanceMs = 50;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.crash.ack";
    NT_VERIFY(fixture.add(id));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));

    // Commit and acknowledge session 1 cleanly before introducing the fault.
    fixture.recordSession(id, "acked");
    NT_VERIFY(nt::waitFor([&] {
        return fixture.retained(id, 0) && fixture.acceptedRows(id) == 2 && fixture.acceptedRows(id, true) == 2;
    }, 5000));
    const auto initialReceipts = fixture.receiptSequences(id);
    NT_COMPARE(initialReceipts.size(), std::size_t{2});
    const std::int64_t ackedSeq1 = initialReceipts.at(0);
    const std::int64_t ackedSeq2 = initialReceipts.at(1);
    NT_VERIFY(ackedSeq1 > 0 && ackedSeq2 > ackedSeq1);

    // Switch the approved helper to crash-before-ack and enqueue session 2.
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.writeManifest(id, "crash-before-ack"));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.approveUpdate(id));

    fixture.recordSession(id, "unacked");
    // Launch 1 receives the first unacknowledged event and crashes before ack.
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) >= 3 && st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_exited";
    }, 5000));
    NT_VERIFY(fixture.retained(id, 2));

    // After the 1 s crash backoff, the host restarts the helper and redelivers
    // the same unacknowledged sequence; the fixture's idempotency check proves
    // the redelivered payload matches.
    const std::int64_t receiptsAfterFirstCrash = fixture.acceptedRows(id, true);
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) > receiptsAfterFirstCrash
            && st && st->state == ExtensionStatus::State::Stopped;
    }, 5000));
    NT_VERIFY(fixture.retained(id, 2));

    const auto duringFaultReceipts = fixture.receiptSequences(id);
    NT_COMPARE(std::count(duringFaultReceipts.cbegin(), duringFaultReceipts.cend(), ackedSeq1), std::ptrdiff_t{1});
    NT_COMPARE(std::count(duringFaultReceipts.cbegin(), duringFaultReceipts.cend(), ackedSeq2), std::ptrdiff_t{1});
    const std::int64_t unackedSeq1 = duringFaultReceipts.at(2);
    NT_VERIFY(unackedSeq1 > ackedSeq2);
    NT_VERIFY(std::count(duringFaultReceipts.cbegin(), duringFaultReceipts.cend(), unackedSeq1) >= 2);

    // Restore a healthy helper across host restart and confirm the unacked
    // session drains to zero while previously acknowledged events stay untouched.
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.writeManifest(id));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.approveUpdate(id));
    NT_VERIFY(nt::waitFor([&] {
        return fixture.retained(id, 0) && fixture.acceptedRows(id) == 4;
    }, 5000));

    const auto finalReceipts = fixture.receiptSequences(id);
    NT_COMPARE(std::count(finalReceipts.cbegin(), finalReceipts.cend(), ackedSeq1), std::ptrdiff_t{1});
    NT_COMPARE(std::count(finalReceipts.cbegin(), finalReceipts.cend(), ackedSeq2), std::ptrdiff_t{1});
    NT_VERIFY(std::count(finalReceipts.cbegin(), finalReceipts.cend(), unackedSeq1) >= 3);
    NT_VERIFY(finalReceipts.back() > unackedSeq1);
}

// An acknowledgement beyond the highest delivered sequence is refused, stops
// and blocks the helper, emits a notice, and leaves every pending outbox row
// intact across host restart.
    void ackAheadIsRefusedAndChangesNothing()
{
    HostFixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.ack.ahead";
    NT_VERIFY(fixture.add(id, "ack-ahead"));
    NT_VERIFY(fixture.start());

    nt::SignalSpy notices(fixture.host->notice);
    fixture.recordSession(id);
    NT_VERIFY(nt::waitFor([&] { return fixture.retained(id, 2); }, 5000));

    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Refused;
    }, 5000));

    const auto refused = fixture.status(id);
    NT_VERIFY(refused.has_value());
    NT_COMPARE(refused->lastError, std::string("extension_invalid_ack"));
    NT_VERIFY(fixture.retained(id, 2));
    NT_VERIFY(notices.count() >= 1);
    const std::int64_t receiptsBeforeInvoke = fixture.acceptedRows(id, true);
    NT_VERIFY(receiptsBeforeInvoke >= 1);

    // Further work is refused without relaunching the blocked helper.
    const auto [reqId, replies] = fixture.invoke(id);
    (void)reqId;
    NT_VERIFY(nt::waitFor([&] { return replies->values.size() == 1; }, 5000));
    NT_VERIFY(!replies->values.front().ok());
    NT_COMPARE(fixture.acceptedRows(id, true), receiptsBeforeInvoke);

    // Durable outbox state is unchanged across host restart.
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.retained(id, 2));
}

// Three consecutive helper crashes within 120 s back off by 1 s then 5 s and
// transition to Crashed, blocking further launches until explicit re-enable.
    void threeConsecutiveCrashesBackOffAndEnterCrashed()
{
    HostFixture fixture;
    fixture.timing.maintenanceMs = 50;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.backoff";
    NT_VERIFY(fixture.add(id, "crash-before-ack"));
    NT_VERIFY(fixture.start());

    nt::SignalSpy notices(fixture.host->notice);
    fixture.recordSession(id);
    NT_VERIFY(nt::waitFor([&] { return fixture.retained(id, 2); }, 5000));

    NT_VERIFY(fixture.host->setEnabled(id, true));

    // Crash 1: enters Stopped with 1 s backoff.
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 1 && st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_exited";
    }, 5000));
    nj::ElapsedTimer sinceCrash1;
    sinceCrash1.start();
    const auto st1 = fixture.status(id);
    NT_VERIFY(st1.has_value());
    NT_COMPARE(st1->message, std::string("Extension stopped; retry is delayed"));
    NT_COMPARE(notices.count(), std::size_t{0});

    // During the 1 s backoff window, immediate launch requests are refused.
    {
        const auto [reqId, delayed] = fixture.invoke(id);
        (void)reqId;
        NT_VERIFY(nt::waitFor([&] { return delayed->values.size() == 1; }, 2000));
        NT_VERIFY(!delayed->values.front().ok());
    }
    const nj::Deadline insideFirstBackoff(350);
    NT_VERIFY(nt::waitFor([&] { return insideFirstBackoff.hasExpired(); }, 1000));
    NT_COMPARE(fixture.acceptedRows(id, true), std::int64_t{1});

    // Crash 2: fires after the 1 s backoff, then backs off for 5 s.
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 2 && st && st->state == ExtensionStatus::State::Stopped;
    }, 4000));
    const std::int64_t gap1Ms = sinceCrash1.elapsedMs();
    NT_VERIFY2(gap1Ms >= 850, "First backoff gap too short: " + std::to_string(gap1Ms) + " ms");
    nj::ElapsedTimer sinceCrash2;
    sinceCrash2.start();
    NT_COMPARE(notices.count(), std::size_t{0});

    // Past the 1 s interval (1.6 s), the 5 s second backoff must still hold.
    const nj::Deadline insideSecondBackoff(1600);
    NT_VERIFY(nt::waitFor([&] { return insideSecondBackoff.hasExpired(); }, 2500));
    NT_COMPARE(fixture.acceptedRows(id, true), std::int64_t{2});
    const auto st2 = fixture.status(id);
    NT_VERIFY(st2.has_value());
    NT_COMPARE(st2->state, ExtensionStatus::State::Stopped);

    // Crash 3: fires after the 5 s backoff and transitions to Crashed.
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 3 && st && st->state == ExtensionStatus::State::Crashed;
    }, 7000));
    const std::int64_t gap2Ms = sinceCrash2.elapsedMs();
    NT_VERIFY2(gap2Ms >= 4500, "Second backoff gap too short: " + std::to_string(gap2Ms) + " ms");
    const auto st3 = fixture.status(id);
    NT_VERIFY(st3.has_value());
    NT_COMPARE(st3->lastError, std::string("extension_exited"));
    NT_COMPARE(st3->message, std::string("Repeated failures; re-enable to retry"));
    NT_VERIFY(notices.count() >= 1);

    // While Crashed, actions fail without starting a fourth process.
    {
        const auto [reqId, blocked] = fixture.invoke(id);
        (void)reqId;
        NT_VERIFY(nt::waitFor([&] { return blocked->values.size() == 1; }, 2000));
        NT_VERIFY(!blocked->values.front().ok());
    }
    NT_COMPARE(fixture.acceptedRows(id, true), std::int64_t{3});

    // Explicit re-enabling clears the Crashed block and permits retry.
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(nt::waitFor([&] { return fixture.acceptedRows(id, true) >= 4; }, 5000));
}

// A helper that sleeps indefinitely on stdin EOF must still be terminated
// within the host shutdown budget, leaving the outbox cleanly closed.
    void retryDelayIgnoresTheTimeOfDay()
{
    // Claim: the delay after a crash is measured as elapsed time. Rejects a
    // clock correction that ends the delay early or stretches it by hours.
    HostFixture fixture;
    fixture.timing.maintenanceMs = 50;
    std::int64_t elapsed = 1'000'000;
    fixture.timing.monotonicClock = [&elapsed] { return elapsed; };
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.clock";
    NT_VERIFY(fixture.add(id, "crash-before-ack"));
    NT_VERIFY(fixture.start());
    fixture.recordSession(id);
    NT_VERIFY(nt::waitFor([&] { return fixture.retained(id, 2); }, 5000));
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 1 && st && st->state == ExtensionStatus::State::Stopped;
    }, 5000));

    // The time of day passes the one second delay. No elapsed time does.
    const nj::Deadline pastDelay(1500);
    NT_VERIFY(nt::waitFor([&] { return pastDelay.hasExpired(); }, 3000));
    NT_COMPARE(fixture.acceptedRows(id, true), std::int64_t{1});

    elapsed += 1000;
    NT_VERIFY(nt::waitFor([&] { return fixture.acceptedRows(id, true) == 2; }, 5000));
}

    void hangOnShutdownCompletesWithinBudget()
{
    HostFixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.hang.shutdown";
    NT_VERIFY(fixture.add(id, "hang-on-shutdown"));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));

    // Start the helper and verify it is live and ready.
    const auto [reqId, action] = fixture.invoke(id);
    (void)reqId;
    NT_VERIFY(nt::waitFor([&] { return action->values.size() == 1; }, 5000));
    NT_VERIFY(action->values.front().ok());
    const auto stReady = fixture.status(id);
    NT_VERIFY(stReady.has_value());
    NT_COMPARE(stReady->state, ExtensionStatus::State::Ready);

    fixture.recordSession(id);
    NT_VERIFY(nt::waitFor([&] { return fixture.retained(id, 0) && fixture.acceptedRows(id) == 2; }, 5000));

    constexpr std::int64_t budgetMs = 1500;
    constexpr std::int64_t slackMs = 500;
    auto clean = std::make_shared<std::optional<bool>>();
    nj::ElapsedTimer elapsed;
    elapsed.start();
    fixture.host->shutdown(std::chrono::milliseconds(budgetMs), [clean](bool ok) { *clean = ok; });
    NT_VERIFY(nt::waitFor([clean] { return clean->has_value(); }, static_cast<int>(budgetMs + slackMs)));
    const std::int64_t shutdownMs = elapsed.elapsedMs();
    NT_VERIFY2(shutdownMs <= budgetMs + slackMs,
               "Shutdown exceeded budget+slack: " + std::to_string(shutdownMs) + " ms");
    NT_COMPARE(*clean, true);
    fixture.host.reset();

    // Verify ExtensionProcess::stop() directly also terminates hang-on-shutdown promptly.
    {
        nt::TempDir procDir("muzaiten-hang-proc-");
        NT_VERIFY(procDir.isValid());
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = nj::Json::array({1});
        manifest.status.id = id;
        manifest.status.version = "1.0";
        manifest.status.executable = fixturePath();
        manifest.arguments = {"--id", id, "--fault", "hang-on-shutdown"};
        manifest.status.capabilities = {"actions", "media.resolve", "playback.report"};
        manifest.status.granted = manifest.status.capabilities;

        ExtensionProcess process(manifest, procDir.filePath("data").string(),
                                 procDir.filePath("state").string(),
                                 procDir.filePath("cache").string());
        NT_VERIFY(process.start());
        NT_VERIFY(nt::waitFor([&] { return process.ready(); }, 5000));
        nj::ElapsedTimer stopTimer;
        stopTimer.start();
        process.stop();
        NT_VERIFY(nt::waitFor([&] { return !process.running(); }, 1500));
        NT_VERIFY(stopTimer.elapsedMs() <= 1500);
    }

    // Reopen host to confirm durable outbox state survived shutdown intact.
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.retained(id, 0));
}

// A helper that never answers the startup hello frame is terminated at the
// 5 s handshake deadline, failing pending callers once with
// extension_hello_timeout and recording the diagnostic code.
    void helloTimeoutFailsPendingRequestAndRecordsError()
{
    HostFixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.hello.timeout";
    const std::string disabled = "example.hello.disabled";
    const std::string changed = "example.hello.changed";
    const std::string mismatch = "example.hello.mismatch";
    fixture.timing.maintenanceMs = 50;
    NT_VERIFY(fixture.add(id, "hello-timeout"));
    NT_VERIFY(fixture.add(disabled, "hello-timeout"));
    NT_VERIFY(fixture.add(changed, "hello-timeout"));
    NT_VERIFY(fixture.add(mismatch, "bad-version"));
    NT_VERIFY(fixture.start());
    for (const auto &helper : {id, disabled, changed, mismatch})
        NT_VERIFY(fixture.host->setEnabled(helper, true));
    fixture.invoke(disabled);
    fixture.invoke(changed);
    fixture.invoke(mismatch);

    nj::ElapsedTimer elapsed;
    elapsed.start();
    const auto [reqId, replies] = fixture.invoke(id);
    (void)reqId;
    NT_VERIFY(nt::waitFor([&] { return replies->values.size() == 1; }, 10000));
    const std::int64_t elapsedMs = elapsed.elapsedMs();

    NT_COMPARE(replies->values.size(), std::size_t{1});
    NT_COMPARE(replies->values.front().status, Async::Status::Failed);
    NT_COMPARE(replies->values.front().error.code, std::string("extension_hello_timeout"));
    NT_VERIFY2(elapsedMs >= 4500 && elapsedMs < 8000,
               "Unexpected hello-timeout duration: " + std::to_string(elapsedMs) + " ms");

    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_hello_timeout";
    }, 3000));
    NT_VERIFY(fixture.readHostLog(id).contains("extension_hello_timeout"));
    NT_VERIFY(nt::waitFor([&] {
        return fixture.status(disabled)->lastError == "extension_hello_timeout"
            && fixture.status(changed)->lastError == "extension_hello_timeout";
    }, 2000));
    NT_VERIFY(fixture.host->setEnabled(disabled, false));
    NT_VERIFY(fixture.writeManifest(changed));
    NT_VERIFY(fixture.status(id)->message.contains("retrying"));

    // With no new requests, only the timed-out, still approved helper retries.
    NT_VERIFY(nt::waitFor([&] {
        return fixture.status(id)->state == ExtensionStatus::State::Crashed;
    }, 22000));
    NT_VERIFY(elapsed.elapsedMs() >= 20500); // Three five-second deadlines plus 1 s and 5 s backoff.
    NT_COMPARE(replies->values.size(), std::size_t{1});
    NT_COMPARE(std::ranges::count(fixture.readHostLog(id), '\n'), 3);
    NT_COMPARE(fixture.status(disabled)->state, ExtensionStatus::State::Disabled);
    NT_COMPARE(std::ranges::count(fixture.readHostLog(disabled), '\n'), 1);
    NT_COMPARE(fixture.status(changed)->state, ExtensionStatus::State::NeedsApproval);
    NT_COMPARE(fixture.status(mismatch)->lastError, std::string("protocol_mismatch"));
    NT_COMPARE(std::ranges::count(fixture.readHostLog(mismatch), '\n'), 1);
}

// A helper that exceeds the 2 s cancellation-reply window is terminated with
// extension_cancel_timeout, while the canceled caller still receives exactly
// one Canceled result immediately.
    void slowCancelTerminatesHelperOnCancelTimeout()
{
    HostFixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.slow.cancel";
    NT_VERIFY(fixture.add(id, "slow-cancel"));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));

    const auto [reqId, replies] = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Ready;
    }, 5000));
    NT_VERIFY(replies->values.empty());

    nj::ElapsedTimer cancelElapsed;
    cancelElapsed.start();
    fixture.host->cancel(reqId);

    // Caller gets its single Canceled result immediately.
    NT_COMPARE(replies->values.size(), std::size_t{1});
    NT_COMPARE(replies->values.front().status, Async::Status::Canceled);
    NT_COMPARE(replies->values.front().error.code, std::string("canceled"));

    // Fixture sleeps 3 s on cancel; host must kill it at the 2 s cancel deadline.
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_cancel_timeout";
    }, 5000));
    const std::int64_t elapsedMs = cancelElapsed.elapsedMs();
    NT_VERIFY2(elapsedMs >= 1800 && elapsedMs < 3500,
               "Unexpected slow-cancel termination duration: " + std::to_string(elapsedMs) + " ms");
    NT_COMPARE(replies->values.size(), std::size_t{1});
    NT_VERIFY(fixture.readHostLog(id).contains("extension_cancel_timeout"));
}

// End-to-end CLI verification of extensions list, disable --acknowledge-backlog,
// and remove-connection against an isolated headless runtime state root.
    void cliExtensionsListDisableBacklogAndRemoveConnection()
{
    const std::string cliBin = cliBinaryPath();
    const std::string runtimeBin = runtimeBinaryPath();
    NT_VERIFY2(isExecutableFile(cliBin), cliBin);
    NT_VERIFY2(isExecutableFile(runtimeBin), runtimeBin);

    nt::TempDir tempDir("muzaiten-ext-cli-");
    NT_VERIFY(tempDir.isValid());
    const fs::path root = tempDir.path();
    const fs::path stateRoot = root / "profile";
    const fs::path homeDir = root / "home";
    const fs::path runDir = root / "run";
    const fs::path manifestDir = stateRoot / "data/extensions";
    const fs::path binDir = root / "bin";
    for (const fs::path &d : {stateRoot, homeDir, runDir, manifestDir, binDir,
                              root / "xdg-data", root / "xdg-state", root / "xdg-cache", root / "xdg-config"}) {
        std::error_code ec;
        fs::create_directories(d, ec);
        NT_VERIFY(!ec);
    }

    const std::string backlogId = "example.cli.backlog";
    const std::string connId = "example.cli.conn";
    const fs::path backlogExe = binDir / (backlogId + ".py");
    const fs::path connExe = binDir / (connId + ".py");
    NT_VERIFY(nt::copyFile(fixturePath(), backlogExe));
    std::error_code ec;
    fs::permissions(backlogExe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);
    NT_VERIFY(nt::copyFile(sessionFixturePath(), connExe));
    fs::permissions(connExe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);

    auto writeManifest = [&](const std::string &id, const fs::path &exe, const nj::Json &args, const nj::Json &caps) {
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", id},
            {"version", "1.0"},
            {"executable", exe.string()},
            {"args", args},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", caps},
            {"actions", nj::Json::array({nj::Json{
                {"id", "fixture"},
                {"label", "Fixture"},
                {"placement", "extensions-menu"},
                {"input", "none"},
            }})},
        };
        return nt::writeFile(manifestDir / (id + ".extension.json"), manifest.dump());
    };
    NT_VERIFY(writeManifest(backlogId, backlogExe,
                            nj::Json::array({"--id", backlogId, "--fault", "no-ack"}),
                            nj::Json::array({"actions", "media.resolve", "playback.report"})));
    NT_VERIFY(writeManifest(connId, connExe,
                            nj::Json::array({"--id", connId}),
                            nj::Json::array({"actions", "connections", "playback.report"})));

    std::vector<std::pair<std::string, std::string>> env;
    if (environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            const std::string_view sv(*entry);
            const std::size_t eq = sv.find('=');
            if (eq == std::string_view::npos) continue;
            const std::string_view key = sv.substr(0, eq);
            if (key.starts_with("MUZAITEN_") || key.starts_with("XDG_")
                || key.starts_with("LASTFM_") || key == "HOME"
                || key == "DBUS_SESSION_BUS_ADDRESS") {
                continue;
            }
            env.emplace_back(std::string(key), std::string(sv.substr(eq + 1)));
        }
    }
    env.emplace_back("HOME", homeDir.string());
    env.emplace_back("XDG_RUNTIME_DIR", runDir.string());
    env.emplace_back("XDG_DATA_HOME", (root / "xdg-data").string());
    env.emplace_back("XDG_STATE_HOME", (root / "xdg-state").string());
    env.emplace_back("XDG_CACHE_HOME", (root / "xdg-cache").string());
    env.emplace_back("XDG_CONFIG_HOME", (root / "xdg-config").string());
    env.emplace_back("MUZAITEN_STATE_ROOT", stateRoot.string());
    env.emplace_back("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    env.emplace_back("MUZAITEN_AUDIO_SINK", "fakesink");
    env.emplace_back("MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS", "1");
    env.emplace_back("QT_QPA_PLATFORM", "offscreen");
    env.emplace_back("GIO_USE_VFS", "local");

    // Launch isolated headless runtime under a private D-Bus session.
    nt::AsyncProcess runtime;
    nt::ProcessSpec runtimeSpec;
    runtimeSpec.executable = runtimeBin;
    runtimeSpec.args = {"--state-root", stateRoot.string()};
    runtimeSpec.inheritEnvironment = false;
    runtimeSpec.env = env;
    runtimeSpec.mergeStderrToStdout = true;
    const auto dbusSession = nt::findExecutable("dbus-run-session");
    if (!inIsolatedTestSession() && dbusSession) {
        runtimeSpec.args.insert(runtimeSpec.args.begin(), runtimeBin);
        runtimeSpec.args.insert(runtimeSpec.args.begin(), "--");
        runtimeSpec.executable = dbusSession->string();
    }
    NT_VERIFY2(runtime.start(runtimeSpec), runtime.startError());
    NT_VERIFY(runtime.waitForStarted(5000));

    auto stopRuntime = nt::makeScopeGuard([&] {
        if (runtime.isRunning()) {
            (void)runCli(cliBin, env, {"--state-root", stateRoot.string(), "--json", "runtime", "stop", "--wait"}, 10000);
            if (!runtime.waitForFinished(5000)) {
                runtime.kill();
                (void)runtime.waitForFinished(2000);
            }
        }
    });

    auto cli = [&](const std::vector<std::string> &subArgs, bool json = true) {
        std::vector<std::string> full{"--state-root", stateRoot.string()};
        if (json) full.push_back("--json");
        full.insert(full.end(), subArgs.begin(), subArgs.end());
        return runCli(cliBin, env, full);
    };

    // Wait for runtime readiness.
    NT_VERIFY2(nt::waitFor([&] {
        if (!runtime.isRunning()) return false;
        const auto res = cli({"runtime", "status"});
        return res.exitCode == 0 && res.jsonValid
            && nj::getBool(res.json, "ok")
            && nj::getBool(res.json, "startup_complete");
    }, 15000), std::string(runtime.peekStandardOutput()));

    // 1. `extensions list` (JSON and plain text) lists both extensions without starting them.
    const auto listedJson = cli({"extensions", "list"});
    NT_COMPARE(listedJson.exitCode, 0);
    NT_VERIFY(listedJson.jsonValid && nj::getBool(listedJson.json, "ok"));
    const auto listedExts = nj::getArrayOrEmpty(listedJson.json, "extensions");
    NT_COMPARE(listedExts.size(), std::size_t{2});
    for (const auto &entry : listedExts) {
        NT_COMPARE(nj::getString(entry, "state"), std::string("disabled"));
    }
    const auto listedPlain = cli({"extensions", "list"}, false);
    NT_COMPARE(listedPlain.exitCode, 0);
    NT_VERIFY(listedPlain.stdoutText.contains(backlogId));
    NT_VERIFY(listedPlain.stdoutText.contains(connId));
    NT_VERIFY(!nt::fileExists(stateRoot / "state/extensions" / backlogId));
    NT_VERIFY(!nt::fileExists(stateRoot / "state/extensions" / connId));

    // 2. `extensions disable --acknowledge-backlog`: produce a real unacked report via play-extension.
    const auto enabledBacklog = cli({"extensions", "enable", backlogId});
    NT_COMPARE(enabledBacklog.exitCode, 0);
    NT_VERIFY(enabledBacklog.jsonValid && nj::getBool(enabledBacklog.json, "ok"));

    const auto played = cli({"play-extension", backlogId, "fixture"});
    NT_COMPARE(played.exitCode, 0);
    NT_VERIFY(played.jsonValid && nj::getBool(played.json, "ok"));

    auto extensionStatus = [&](const std::string &id) -> nj::Json {
        const auto res = cli({"extensions", "status", id});
        if (res.exitCode != 0 || !res.jsonValid) return nj::Json::object();
        const auto arr = nj::getArrayOrEmpty(res.json, "extensions");
        return arr.empty() ? nj::Json::object() : arr.front();
    };

    NT_VERIFY(nt::waitFor([&] {
        return nj::getInt64(extensionStatus(backlogId), "outbox_backlog") >= 1;
    }, 10000));
    const std::int64_t backlogBeforeDisable = nj::getInt64(extensionStatus(backlogId), "outbox_backlog");
    NT_VERIFY(backlogBeforeDisable >= 1);

    // Disable without --acknowledge-backlog is refused and keeps the extension enabled.
    const auto refusedDisable = cli({"extensions", "disable", backlogId});
    NT_VERIFY(refusedDisable.exitCode != 0);
    NT_VERIFY(nj::getString(extensionStatus(backlogId), "state") != "disabled");

    // Disable with --acknowledge-backlog succeeds and retains the pending backlog.
    const auto ackedDisable = cli({"extensions", "disable", backlogId, "--acknowledge-backlog"});
    NT_COMPARE(ackedDisable.exitCode, 0);
    NT_VERIFY(ackedDisable.jsonValid && nj::getBool(ackedDisable.json, "ok"));
    const auto afterDisable = extensionStatus(backlogId);
    NT_COMPARE(nj::getString(afterDisable, "state"), std::string("disabled"));
    NT_VERIFY(nj::getInt64(afterDisable, "outbox_backlog") >= backlogBeforeDisable);

    // 3. `extensions remove-connection`: connect, verify stale-generation refusal, then retire.
    const auto enabledConn = cli({"extensions", "enable", connId});
    NT_COMPARE(enabledConn.exitCode, 0);
    const auto connected = cli({"extensions", "connect", connId});
    NT_COMPARE(connected.exitCode, 0);

    std::string activeConnId;
    std::int64_t activeGen = 0;
    NT_VERIFY(nt::waitFor([&] {
        const auto conns = nj::getArrayOrEmpty(extensionStatus(connId), "connections");
        for (const auto &c : conns) {
            if (!nj::getBool(c, "retired") && nj::getBool(c, "connected")) {
                activeConnId = nj::getString(c, "connection");
                activeGen = nj::getInt64(c, "generation");
                return !activeConnId.empty() && activeGen > 0;
            }
        }
        return false;
    }, 10000));

    // Wrong generation is refused and leaves the connection active.
    const auto wrongGen = cli({"extensions", "remove-connection", connId, activeConnId,
                               std::to_string(activeGen + 99)});
    NT_VERIFY(wrongGen.exitCode != 0);

    // Matching connection and generation retires the association.
    const auto removed = cli({"extensions", "remove-connection", connId, activeConnId,
                              std::to_string(activeGen)});
    NT_COMPARE(removed.exitCode, 0);
    NT_VERIFY(removed.jsonValid && nj::getBool(removed.json, "ok"));

    NT_VERIFY(nt::waitFor([&] {
        const auto conns = nj::getArrayOrEmpty(extensionStatus(connId), "connections");
        bool sawRetired = false;
        for (const auto &c : conns) {
            if (!nj::getBool(c, "retired")) return false;
            if (nj::getString(c, "connection") == activeConnId) sawRetired = true;
        }
        return sawRetired;
    }, 10000));

    // Cleanly stop the runtime and verify exit 0.
    const auto stopped = cli({"runtime", "stop", "--wait"});
    NT_COMPARE(stopped.exitCode, 0);
    NT_VERIFY(runtime.waitForFinished(5000));
    NT_COMPARE(runtime.exitCode(), 0);
}

};

NT_MAIN(ExtensionFaultModesTest)
