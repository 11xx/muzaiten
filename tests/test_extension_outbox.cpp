#include "core/MediaRef.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionOutbox.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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

bool containsCaseInsensitive(std::string_view haystack, std::string_view needle)
{
    if (needle.empty()) return true;
    auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                          [](unsigned char a, unsigned char b) {
                              return std::tolower(a) == std::tolower(b);
                          });
    return it != haystack.end();
}

std::string blobAsString(const nj::SqliteStmt &stmt, int col)
{
    const auto view = stmt.columnBlobView(col);
    return std::string(reinterpret_cast<const char *>(view.data()), view.size());
}

bool bindBlobString(nj::SqliteStmt &stmt, int index, std::string_view data)
{
    return stmt.bindBlob(index, std::span<const std::uint8_t>(
                                    reinterpret_cast<const std::uint8_t *>(data.data()), data.size()));
}

void awaitCallback(auto ready)
{
    if (!nt::waitFor(std::move(ready), 5000)) {
        nt::recordFailure(__FILE__, __LINE__, "The outbox callback did not finish");
    }
}

struct Completion {
    bool done = false;
    bool ok = false;
    std::string error;
};

struct Pending {
    bool done = false;
    std::vector<ExtensionOutboxEvent> events;
    std::string error;
};

struct Backlogs {
    bool done = false;
    std::vector<ExtensionBacklog> values;
    std::string error;
};

class Box {
public:
    explicit Box(const fs::path &path) : outbox(std::make_unique<ExtensionOutbox>(path.string())) {}
    explicit Box(const std::string &path) : outbox(std::make_unique<ExtensionOutbox>(path)) {}
    ~Box() { close(); }

    std::unique_ptr<ExtensionOutbox> outbox;

    std::shared_ptr<Completion> initialize()
    {
        auto result = std::make_shared<Completion>();
        outbox->initialize([result](bool ok, std::string error) {
            result->ok = ok;
            result->error = std::move(error);
            result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }

    std::shared_ptr<Completion> append(const std::string &extension, const nj::Json &event)
    {
        auto result = std::make_shared<Completion>();
        outbox->append(extension, event, [result](bool ok, std::string error) {
            result->ok = ok;
            result->error = std::move(error);
            result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }

    std::shared_ptr<Completion> acknowledge(const std::string &extension, std::vector<std::int64_t> delivered)
    {
        auto result = std::make_shared<Completion>();
        outbox->acknowledge(extension, std::move(delivered), [result](bool ok, std::string error) {
            result->ok = ok;
            result->error = std::move(error);
            result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }

    std::shared_ptr<Pending> pending(const std::string &extension, std::int64_t after = 0, int limit = 256)
    {
        auto result = std::make_shared<Pending>();
        outbox->pending(extension, after, limit, [result](std::vector<ExtensionOutboxEvent> events, std::string error) {
            result->events = std::move(events);
            result->error = std::move(error);
            result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }

    std::shared_ptr<Backlogs> backlogs()
    {
        auto result = std::make_shared<Backlogs>();
        outbox->backlogs([result](std::vector<ExtensionBacklog> values, std::string error) {
            result->values = std::move(values);
            result->error = std::move(error);
            result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }

    bool manage(const ExtensionReportGroup &group, ExtensionReportAction action,
                ExtensionConnectionRef current = {}, std::ptrdiff_t connections = 0)
    {
        auto result = std::make_shared<Completion>();
        outbox->manageReports(group, current, connections, action, [result](bool ok, std::string error) {
            result->ok = ok;
            result->error = std::move(error);
            result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result->ok;
    }

    bool close()
    {
        if (!outbox) return true;
        auto closed = std::make_shared<bool>(false);
        outbox->shutdown([closed] { *closed = true; });
        const bool completed = nt::waitFor([closed] { return *closed; }, 5000);
        outbox.reset();
        return completed;
    }
};

nj::Json sessionEvent(const std::string &session, int sequence, const std::string &kind = "ended")
{
    return nj::Json{
        {"session", session},
        {"event_seq", sequence},
        {"kind", kind},
        {"item", "fixture"},
        {"at_ms", nowEpochMs()},
        {"audible_ms", 12345},
        {"accounting_method", "estimated-rendered-progress"},
        {"report_context", nj::Json{{"stream_id", "durable-correlation"}}},
    };
}

struct Connection {
    fs::path path;
    nj::SqliteDb db;
    Connection() = default;
    explicit Connection(fs::path dbPath) : path(std::move(dbPath)) {}
    explicit Connection(const std::string &dbPath) : path(dbPath) {}
    bool open(bool readOnly = false, int busyTimeoutMs = 100)
    {
        nj::SqliteOpenOptions opts;
        opts.readOnly = readOnly;
        opts.createIfMissing = !readOnly;
        opts.walMode = false;
        opts.busyTimeoutMs = busyTimeoutMs;
        auto opened = nj::SqliteDb::open(path, opts);
        if (!opened) return false;
        db = std::move(*opened);
        return true;
    }
    bool exec(std::string_view sql) { return db.exec(sql).has_value(); }
};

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

class HostFixture {
public:
    nt::TempDir directory{"muzaiten-outbox-host-"};
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        timing.maintenanceMs = 25;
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
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool ok) { *flushed = ok; });
            [[maybe_unused]] const bool flushedOk = nt::waitFor([flushed] { return flushed->has_value(); }, 5000);
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            [[maybe_unused]] const bool stoppedOk = nt::waitFor([stopped] { return *stopped; }, 5000);
        }
        settings.reset();
    }

    fs::path executable(const std::string &id) const
    {
        return directory.filePath("bin/" + id + ".py");
    }

    fs::path extensionState(const std::string &id) const { return fs::path(paths.stateRoot) / id; }

    bool add(const std::string &id)
    {
        const std::string source = fixturePath();
        if (!isExecutableFile(source)) return false;
        if (!nt::copyFile(source, executable(id))) return false;
        std::error_code ec;
        fs::permissions(executable(id), fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Offline fixture"},
            {"version", "1.0"},
            {"executable", executable(id).string()},
            {"args", nj::Json::array({"--id", id})},
            {"protocol_versions", nj::Json::array({1})},
            {"requires_features", nj::Json::array({"stream-transport"})},
            {"capabilities", nj::Json::array({"actions", "media.resolve", "playback.report"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "fixture"},
                {"label", "Fixture"},
                {"placement", "extensions-menu"},
                {"input", "none"},
            }})},
        };
        return nt::writeFile(fs::path(paths.manifestDirs.front()) / (id + ".extension.json"), manifest.dump());
    }

    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(directory.filePath("settings.sqlite").string());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        return nt::waitFor([this] { return host->isStorageHealthy(); }, 5000);
    }

    std::optional<bool> close(std::chrono::milliseconds budget = std::chrono::milliseconds(2000))
    {
        if (!host) return true;
        auto clean = std::make_shared<std::optional<bool>>();
        host->shutdown(budget, [clean](bool ok) { *clean = ok; });
        if (!nt::waitFor([clean] { return clean->has_value(); }, 5000)) return std::nullopt;
        host.reset();
        return *clean;
    }

    std::vector<nj::Json> acceptedEvents(const std::string &id) const
    {
        std::vector<nj::Json> out;
        const fs::path path = extensionState(id) / "accepted.sqlite";
        if (!nt::fileExists(path)) return out;
        Connection conn(path);
        if (!conn.open(/*readOnly=*/true, 100)) return out;
        auto query = conn.db.prepare("SELECT payload FROM accepted ORDER BY session, event_seq");
        if (!query) return out;
        while (true) {
            auto row = query->step();
            if (!row || !*row) break;
            const auto parsed = nj::parseJson(blobAsString(*query, 0));
            out.push_back((parsed && parsed->is_object()) ? *parsed : nj::Json::object());
        }
        return out;
    }

    std::vector<std::int64_t> receiptSequences(const std::string &id) const
    {
        std::vector<std::int64_t> out;
        const fs::path path = extensionState(id) / "accepted.sqlite";
        if (!nt::fileExists(path)) return out;
        Connection conn(path);
        if (!conn.open(/*readOnly=*/true, 100)) return out;
        auto query = conn.db.prepare("SELECT seq FROM receipts ORDER BY rowid");
        if (!query) return out;
        while (true) {
            auto row = query->step();
            if (!row || !*row) break;
            out.push_back(query->columnInt64(0));
        }
        return out;
    }

    std::vector<std::pair<std::int64_t, nj::Json>> outboxEvents(const std::string &id) const
    {
        std::vector<std::pair<std::int64_t, nj::Json>> out;
        Connection conn(paths.outboxPath);
        if (!conn.open(/*readOnly=*/true, 100)) return out;
        auto query = conn.db.prepare("SELECT seq, payload FROM events WHERE extension_id=? ORDER BY seq");
        if (!query) return out;
        (void)query->bind(1, id);
        while (true) {
            auto row = query->step();
            if (!row || !*row) break;
            const auto parsed = nj::parseJson(blobAsString(*query, 1));
            out.emplace_back(query->columnInt64(0),
                             (parsed && parsed->is_object()) ? *parsed : nj::Json::object());
        }
        return out;
    }

    bool execOutbox(std::string_view sql) const
    {
        Connection conn(paths.outboxPath);
        if (!conn.open(/*readOnly=*/false, 2000)) return false;
        return conn.exec(sql);
    }
};

PlaybackSessionEvent makePlaybackEvent(const std::string &extensionId, const std::string &sessionId,
                                       std::uint32_t seq, PlaybackSessionEvent::Kind kind,
                                       std::int64_t atMs, std::int64_t positionMs, std::int64_t audibleMs,
                                       PlaybackSessionEvent::EndReason reason = PlaybackSessionEvent::EndReason::None)
{
    PlaybackSessionEvent event;
    event.sessionId = sessionId;
    event.eventSeq = seq;
    event.kind = kind;
    event.trackPath = MediaRef{extensionId, "fixture"}.toUri();
    event.atMs = atMs;
    event.positionMs = positionMs;
    event.audibleMs = audibleMs;
    event.endReason = reason;
    event.reportContext = nj::Json{{"stream_id", "retry-correlation"}};
    return event;
}

} // namespace

class ExtensionOutboxTest final {
public:
    NT_SUITE(ExtensionOutboxTest)
    NT_CASE(cumulativeAckIsScopedAndDurable)
    NT_CASE(duplicateKeysCannotDuplicateOrRewriteFacts)
    NT_CASE(recoveryEndsOpenSessionOnceWithCheckpointedProgress)
    NT_CASE(recoveryStripsStartedAndSeekedOnlyFields)
    NT_CASE(deliveryLimitNeverTruncatesUnacknowledgedRetention)
    NT_CASE(failedAckDoesNotClaimDurabilityOrClearBacklog)
    NT_CASE(callsAfterShutdownFailWithoutTheWorker)
    NT_CASE(schemaOneMigrationPreservesBytesAndRollsBackOnRecoveryFailure)
    NT_CASE(schemaTwoMigrationPreservesConnectionsAndEnrichesEvents)
    NT_CASE(faultyMigrationDroppingUnackedRowsFailsAndRollsBack)
    NT_CASE(sessionListenCorrelationIsIdempotentAndRejectsConflict)
    NT_CASE(migrateFingerprintPreservesConnectionIdAndBumpsGeneration)
    NT_CASE(newerStoreIsRefusedWithoutChangingItsJournalMode)
    NT_CASE(reportDecisionsAreAtomicScopedAndDurable)
    NT_CASE(failedNonStartAppendsAreRetriedInOrderAndRecover)
    NT_CASE(unrecoveredEndedAppendKeepsSessionOpenForRestartRecovery)
    NT_END_SUITE()

    void reportDecisionsAreAtomicScopedAndDurable()
{
    nt::TempDir dir("muzaiten-outbox-dec-");
    const fs::path path = dir.filePath("outbox.sqlite");
    const std::string id = "example.a";
    Box box(path);
    NT_VERIFY(box.initialize()->ok);
    const auto first = sessionEvent("first", 1);
    NT_VERIFY(box.append(id, first)->ok);
    NT_VERIFY(box.append("example.b", first)->ok);
    auto bound = sessionEvent("bound", 1);
    bound["connection"] = "retired";
    NT_VERIFY(box.append(id, bound)->ok);
    const auto snapshot = box.backlogs()->values;
    NT_COMPARE(snapshot.size(), std::size_t{2});
    NT_COMPARE(snapshot[0].groups.size(), std::size_t{2});
    const auto group = snapshot[0].groups[0];
    NT_VERIFY(group.connection.empty());
    NT_VERIFY(!box.manage(snapshot[0].groups[1], ExtensionReportAction::ValidateRetry));
    NT_VERIFY(box.manage(group, ExtensionReportAction::Hide));
    NT_VERIFY(!box.manage(group, ExtensionReportAction::Discard));
    NT_COMPARE(box.pending(id)->events.size(), std::size_t{2});
    NT_VERIFY(box.close());
    Box reopened(path);
    NT_VERIFY(reopened.initialize()->ok);
    const auto hidden = reopened.backlogs()->values[0].groups[0];
    NT_COMPARE(hidden.visible, std::int64_t{0});
    NT_COMPARE(hidden.oldestVisibleMs, std::int64_t{0});
    auto second = sessionEvent("second", 1);
    second["at_ms"] = hidden.oldestMs + 1000;
    NT_VERIFY(reopened.append(id, second)->ok);
    NT_VERIFY(!reopened.manage(hidden, ExtensionReportAction::Discard));
    const auto fresh = reopened.backlogs()->values[0].groups[0];
    NT_COMPARE(fresh.visible, std::int64_t{1});
    NT_COMPARE(fresh.oldestVisibleMs, hidden.oldestMs + 1000);
    NT_COMPARE(fresh.oldestMs, hidden.oldestMs);
    NT_COMPARE(fresh.count, std::int64_t{2});
    {
        Connection inspect(path);
        NT_VERIFY(inspect.open());
        NT_VERIFY(inspect.exec("INSERT INTO session_listens(extension_id,session,listen_id,created_ms) VALUES('example.a','first','listen',1)"));
        NT_VERIFY(inspect.exec("CREATE TRIGGER refuse_discard BEFORE UPDATE OF discarded_ms ON events WHEN OLD.session='second' "
                               "BEGIN SELECT RAISE(ABORT,'test'); END"));
        NT_VERIFY(!reopened.manage(fresh, ExtensionReportAction::Discard));
        NT_COMPARE(reopened.pending(id)->events.size(), std::size_t{3});
        NT_VERIFY(inspect.exec("DROP TRIGGER refuse_discard"));
        NT_VERIFY(reopened.manage(fresh, ExtensionReportAction::Discard));
        NT_VERIFY(reopened.append(id, first)->ok);
        NT_VERIFY(reopened.acknowledge(id, {group.lastSequence})->ok);
        {
            auto sql = inspect.db.prepare("SELECT COUNT(*),COUNT(acked_ms) FROM events WHERE discarded_ms IS NOT NULL");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 2);
            NT_COMPARE(sql->columnInt(1), 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT listen_id FROM session_listens");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnText(0), std::string("listen"));
        }
    }
    NT_VERIFY(reopened.close());
    Box finalBox(path);
    NT_VERIFY(finalBox.initialize()->ok);
    const auto finalPendingA = finalBox.pending(id);
    NT_COMPARE(finalPendingA->events.size(), std::size_t{1});
    NT_COMPARE(finalPendingA->events[0].connectionId, std::string("retired"));
    NT_COMPARE(finalBox.pending("example.b")->events.size(), std::size_t{1});
}

// Claim: acknowledging A never acknowledges interleaved B events, and the
// committed result survives reopen. Rejects an UPDATE scoped only by sequence.
    void cumulativeAckIsScopedAndDurable()
{
    nt::TempDir directory("muzaiten-outbox-ack-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box first(path);
    const auto initialized = first.initialize();
    NT_VERIFY(initialized->done && initialized->ok);
    for (int i = 1; i <= 2; ++i) {
        NT_VERIFY(first.append("example.a", sessionEvent("a" + std::to_string(i), 1))->ok);
        NT_VERIFY(first.append("example.b", sessionEvent("b" + std::to_string(i), 1))->ok);
    }
    const auto beforeA = first.pending("example.a");
    const auto beforeB = first.pending("example.b");
    NT_VERIFY(beforeA->done && beforeA->error.empty());
    NT_VERIFY(beforeB->done && beforeB->error.empty());
    NT_COMPARE(beforeA->events.size(), std::size_t{2});
    NT_COMPARE(beforeB->events.size(), std::size_t{2});
    NT_VERIFY(beforeB->events.front().sequence < beforeA->events.back().sequence);
    NT_VERIFY(first.acknowledge("example.a", {beforeA->events.front().sequence, beforeA->events.back().sequence})->ok);
    NT_VERIFY(first.close());
    Box reopened(path);
    NT_VERIFY(reopened.initialize()->ok);
    const auto afterA = reopened.pending("example.a");
    const auto afterB = reopened.pending("example.b");
    NT_VERIFY(afterA->done && afterA->error.empty());
    NT_VERIFY(afterB->done && afterB->error.empty());
    NT_VERIFY(afterA->events.empty());
    NT_COMPARE(afterB->events.size(), std::size_t{2});
    NT_COMPARE(afterB->events.front().sequence, beforeB->events.front().sequence);
    NT_COMPARE(afterB->events.back().sequence, beforeB->events.back().sequence);
}

// Claim: a stable event key is idempotent and cannot be used to rewrite its
// facts. Rejects duplicate retained rows or accepting conflicting payloads.
    void duplicateKeysCannotDuplicateOrRewriteFacts()
{
    nt::TempDir directory("muzaiten-outbox-dup-");
    NT_VERIFY(directory.isValid());
    Box box(directory.filePath("extensions.sqlite"));
    NT_VERIFY(box.initialize()->ok);
    auto original = sessionEvent("session", 1);
    NT_VERIFY(box.append("example.a", original)->ok);
    NT_VERIFY(box.append("example.a", original)->ok);
    auto conflicting = original;
    conflicting["audible_ms"] = 99999;
    const auto rejected = box.append("example.a", conflicting);
    NT_VERIFY(rejected->done && !rejected->ok);
    NT_VERIFY(!rejected->error.empty());
    const auto retained = box.pending("example.a");
    NT_VERIFY(retained->done && retained->error.empty());
    NT_COMPARE(retained->events.size(), std::size_t{1});
    NT_COMPARE(retained->events.front().data, original);
}

// Claim: restarting after an open session appends one interrupted terminal
// event with its last durable progress/context. Rejects missing, inflated or
// repeatedly synthesized endings.
    void recoveryEndsOpenSessionOnceWithCheckpointedProgress()
{
    nt::TempDir directory("muzaiten-outbox-rec-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box first(path);
    NT_VERIFY(first.initialize()->ok);
    const auto started = sessionEvent("session", 1, "started");
    const auto progress = sessionEvent("session", 2, "progress");
    NT_VERIFY(first.append("example.a", started)->ok);
    NT_VERIFY(first.append("example.a", progress)->ok);
    const auto before = first.pending("example.a");
    NT_COMPARE(before->events.size(), std::size_t{2});
    NT_VERIFY(first.close());
    Box recovered(path);
    NT_VERIFY(recovered.initialize()->ok);
    const auto after = recovered.pending("example.a");
    NT_VERIFY(after->done && after->error.empty());
    NT_COMPARE(after->events.size(), std::size_t{3});
    NT_COMPARE(after->events.front().sequence, before->events.front().sequence);
    NT_COMPARE(after->events.at(1).sequence, before->events.at(1).sequence);
    const auto terminal = after->events.back().data;
    NT_COMPARE(nj::getInt64(terminal, "event_seq"), std::int64_t{3});
    NT_COMPARE(nj::getString(terminal, "kind"), std::string("ended"));
    NT_COMPARE(nj::getString(terminal, "reason"), std::string("interrupted"));
    NT_VERIFY(nj::getBool(terminal, "recovered"));
    NT_COMPARE(nj::getValue(terminal, "audible_ms"), nj::getValue(progress, "audible_ms"));
    NT_COMPARE(nj::getValue(terminal, "report_context"), nj::getValue(progress, "report_context"));
    NT_VERIFY(recovered.close());
    Box again(path);
    NT_VERIFY(again.initialize()->ok);
    const auto stable = again.pending("example.a");
    NT_COMPARE(stable->events.size(), std::size_t{3});
    NT_COMPARE(stable->events.back().sequence, after->events.back().sequence);
    NT_COMPARE(stable->events.back().data, terminal);
}

    void recoveryStripsStartedAndSeekedOnlyFields()
{
    nt::TempDir directory("muzaiten-outbox-strip-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    const std::string extId = "example.recovery";
    const std::int64_t baseMs = nowEpochMs();

    {
        Box first(path);
        NT_VERIFY(first.initialize()->ok);

        PlaybackSessionEvent started = makePlaybackEvent(
            extId, "after-started", 1, PlaybackSessionEvent::Kind::Started,
            baseMs, 0, 0);
        started.userInitiated = true;
        started.gaplessFrom = "prev-session-1";
        started.prospectiveStart = true;
        started.error = "transient-error";
        started.listenId = "listen-started";
        const nj::Json startedJson = started.toJson();
        NT_VERIFY(startedJson.contains("user_initiated"));
        NT_VERIFY(startedJson.contains("gapless_from"));
        NT_VERIFY(startedJson.contains("prospective"));
        NT_VERIFY(startedJson.contains("error"));
        NT_VERIFY(first.append(extId, startedJson)->ok);

        PlaybackSessionEvent seekStart = makePlaybackEvent(
            extId, "after-seeked", 1, PlaybackSessionEvent::Kind::Started,
            baseMs + 100, 0, 0);
        seekStart.userInitiated = true;
        NT_VERIFY(first.append(extId, seekStart.toJson())->ok);

        PlaybackSessionEvent seeked = makePlaybackEvent(
            extId, "after-seeked", 2, PlaybackSessionEvent::Kind::Seeked,
            baseMs + 200, 45000, 3200);
        seeked.seekFromMs = 3200;
        seeked.listenId = "listen-seeked";
        const nj::Json seekedJson = seeked.toJson();
        NT_VERIFY(seekedJson.contains("from_ms"));
        NT_VERIFY(first.append(extId, seekedJson)->ok);
        NT_VERIFY(first.close());
    }

    Box recovered(path);
    NT_VERIFY(recovered.initialize()->ok);
    const auto after = recovered.pending(extId);
    NT_VERIFY(after->done && after->error.empty());

    nj::Json endedAfterStarted = nj::Json::object();
    nj::Json endedAfterSeeked = nj::Json::object();
    for (const auto &ev : after->events) {
        if (nj::getString(ev.data, "kind") != "ended") continue;
        const std::string sess = nj::getString(ev.data, "session");
        if (sess == "after-started") endedAfterStarted = ev.data;
        if (sess == "after-seeked") endedAfterSeeked = ev.data;
    }

    NT_VERIFY(!endedAfterStarted.empty());
    NT_COMPARE(nj::getInt64(endedAfterStarted, "event_seq"), std::int64_t{2});
    NT_COMPARE(nj::getString(endedAfterStarted, "reason"), std::string("interrupted"));
    NT_VERIFY(nj::getBool(endedAfterStarted, "recovered"));
    NT_COMPARE(nj::getString(endedAfterStarted, "listen_id"), std::string("listen-started"));
    NT_VERIFY(!endedAfterStarted.contains("user_initiated"));
    NT_VERIFY(!endedAfterStarted.contains("gapless_from"));
    NT_VERIFY(!endedAfterStarted.contains("prospective"));
    NT_VERIFY(!endedAfterStarted.contains("error"));
    NT_VERIFY(!endedAfterStarted.contains("from_ms"));

    NT_VERIFY(!endedAfterSeeked.empty());
    NT_COMPARE(nj::getInt64(endedAfterSeeked, "event_seq"), std::int64_t{3});
    NT_COMPARE(nj::getString(endedAfterSeeked, "reason"), std::string("interrupted"));
    NT_VERIFY(nj::getBool(endedAfterSeeked, "recovered"));
    NT_COMPARE(nj::getInt64(endedAfterSeeked, "position_ms"), std::int64_t{45000});
    NT_COMPARE(nj::getInt64(endedAfterSeeked, "audible_ms"), std::int64_t{3200});
    NT_COMPARE(nj::getString(endedAfterSeeked, "listen_id"), std::string("listen-seeked"));
    NT_VERIFY(!endedAfterSeeked.contains("from_ms"));
    NT_VERIFY(!endedAfterSeeked.contains("user_initiated"));
    NT_VERIFY(!endedAfterSeeked.contains("gapless_from"));
    NT_VERIFY(!endedAfterSeeked.contains("prospective"));
    NT_VERIFY(!endedAfterSeeked.contains("error"));
}

// Claim: the 256-event bound limits a delivery page, never durable retention.
// Rejects dropping the unacknowledged tail when a provider stops accepting it.
    void deliveryLimitNeverTruncatesUnacknowledgedRetention()
{
    nt::TempDir directory("muzaiten-outbox-lim-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box first(path);
    NT_VERIFY(first.initialize()->ok);
    struct Batch {
        int done = 0;
        bool ok = true;
    };
    const auto batch = std::make_shared<Batch>();
    for (int i = 1; i <= 300; ++i) {
        const std::string kind = i == 1 ? "started" : i == 300 ? "ended" : "progress";
        first.outbox->append("example.a", sessionEvent("long-session", i, kind),
                             [batch](bool ok, std::string) {
                                 ++batch->done;
                                 batch->ok = batch->ok && ok;
                             });
    }
    NT_VERIFY(nt::waitFor([batch] { return batch->done == 300; }, 15000));
    NT_VERIFY(batch->ok);
    const auto page = first.pending("example.a", 0, 1000);
    NT_VERIFY(page->done && page->error.empty());
    NT_COMPARE(page->events.size(), std::size_t{256});
    const auto tail = first.pending("example.a", page->events.back().sequence);
    NT_COMPARE(tail->events.size(), std::size_t{44});
    const auto backlog = first.backlogs();
    NT_VERIFY(backlog->done && backlog->error.empty());
    NT_COMPARE(backlog->values.size(), std::size_t{1});
    NT_COMPARE(backlog->values.front().count, std::int64_t{300});
    NT_VERIFY(backlog->values.front().oldestMs > 0);
    NT_VERIFY(first.close());
    Box reopened(path);
    NT_VERIFY(reopened.initialize()->ok);
    const auto retained = reopened.backlogs();
    NT_COMPARE(retained->values.size(), std::size_t{1});
    NT_COMPARE(retained->values.front().count, std::int64_t{300});
}

// Claim: a failed SQLite acknowledgement write cannot report durable success
// or erase pending events. Rejects releasing the delivery window on acceptance
// before a successful write transaction.
    void failedAckDoesNotClaimDurabilityOrClearBacklog()
{
    nt::TempDir directory("muzaiten-outbox-fack-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box box(path);
    NT_VERIFY(box.initialize()->ok);
    NT_VERIFY(box.append("example.a", sessionEvent("session", 1))->ok);
    const auto before = box.pending("example.a");
    NT_COMPARE(before->events.size(), std::size_t{1});
    Connection blocker(path);
    NT_VERIFY(blocker.open());
    NT_VERIFY(blocker.exec(
        "CREATE TRIGGER fail_ack BEFORE UPDATE ON events BEGIN SELECT RAISE(ABORT, 'ack write failed'); END"));
    const auto failed = box.acknowledge("example.a", {before->events.front().sequence});
    NT_VERIFY(failed->done && !failed->ok);
    NT_VERIFY(!failed->error.empty());
    NT_VERIFY(blocker.exec("DROP TRIGGER fail_ack"));
    const auto after = box.pending("example.a");
    NT_VERIFY(after->done && after->error.empty());
    NT_COMPARE(after->events.size(), std::size_t{1});
    NT_COMPARE(after->events.front().sequence, before->events.front().sequence);
}

// Claim: every entry point completes with failure after shutdown without
// touching the worker, which the finished thread has already deleted. Rejects
// re-issuing work through a dangling worker pointer.
    void callsAfterShutdownFailWithoutTheWorker()
{
    nt::TempDir directory("muzaiten-outbox-shut-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box box(path);
    NT_VERIFY(box.initialize()->ok);
    auto closed = std::make_shared<bool>(false);
    box.outbox->shutdown([closed] { *closed = true; });
    NT_VERIFY(nt::waitFor([closed] { return *closed; }, 5000));

    auto initialized = std::make_shared<Completion>();
    box.outbox->initialize([initialized](bool ok, std::string error) {
        initialized->ok = ok;
        initialized->error = std::move(error);
        initialized->done = true;
    });
    awaitCallback([&] { return initialized->done; });
    NT_VERIFY(!initialized->ok);
    NT_VERIFY(!initialized->error.empty());

    const auto appended = box.append("example.a", sessionEvent("session", 1));
    NT_VERIFY(!appended->ok);
    NT_VERIFY(!appended->error.empty());

    const auto acknowledged = box.acknowledge("example.a", {1});
    NT_VERIFY(!acknowledged->ok);
    NT_VERIFY(!acknowledged->error.empty());

    const auto pending = box.pending("example.a");
    NT_VERIFY(pending->events.empty());
    NT_VERIFY(!pending->error.empty());

    const auto backlogs = box.backlogs();
    NT_VERIFY(backlogs->values.empty());
    NT_VERIFY(!backlogs->error.empty());
}

// A real schema-1 store with noncanonical JSON bytes, a historical ack and
// an open session survives migration. A failing recovery insert must roll
// back the schema bump, leaving the exact same input available to retry.
    void schemaOneMigrationPreservesBytesAndRollsBackOnRecoveryFailure()
{
    nt::TempDir directory("muzaiten-outbox-s1-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    const std::string finished(R"({ "session": "finished", "kind":"ended", "event_seq":1 })");
    const std::string progress(R"({ "session": "open", "event_seq":4, "at_ms":222, "kind":"progress", "audible_ms":444 })");
    {
        Connection legacy(path);
        NT_VERIFY(legacy.open());
        NT_VERIFY(legacy.exec("PRAGMA user_version=1"));
        NT_VERIFY(legacy.exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL,event_seq INTEGER NOT NULL,payload BLOB NOT NULL,created_ms INTEGER NOT NULL,acked_ms INTEGER,UNIQUE(extension_id,session,event_seq))"));
        NT_VERIFY(legacy.exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"));
        NT_VERIFY(legacy.exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL,event_seq INTEGER NOT NULL,payload BLOB NOT NULL,ended INTEGER NOT NULL,PRIMARY KEY(extension_id,session))"));
        auto sql = legacy.db.prepare("INSERT INTO events VALUES (?, 'example.a', ?, ?, ?, ?, ?)");
        NT_VERIFY(sql.has_value());
        for (const bool ended : {true, false}) {
            sql->resetAndClear();
            (void)sql->bind(1, ended ? 4 : 8);
            (void)sql->bind(2, ended ? std::string_view("finished") : std::string_view("open"));
            (void)sql->bind(3, ended ? 1 : 4);
            NT_VERIFY(bindBlobString(*sql, 4, ended ? finished : progress));
            (void)sql->bind(5, ended ? 111 : 222);
            if (ended) (void)sql->bind(6, 333);
            else (void)sql->bindNull(6);
            NT_VERIFY(sql->exec().has_value());
        }
        sql->reset();
        NT_VERIFY(legacy.exec("INSERT INTO sessions SELECT extension_id,session,event_seq,payload,(acked_ms IS NOT NULL) FROM events"));
        NT_VERIFY(legacy.exec("UPDATE sqlite_sequence SET seq=100 WHERE name='events'"));
        NT_VERIFY(legacy.exec("CREATE TRIGGER fault_recovery BEFORE INSERT ON events BEGIN SELECT RAISE(ABORT,'synthetic fault'); END"));
    }

    Box migration(path);
    NT_VERIFY(!migration.initialize()->ok);
    {
        Connection inspect(path);
        NT_VERIFY(inspect.open());
        {
            auto sql = inspect.db.prepare("PRAGMA journal_mode");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnText(0), std::string("delete"));
        }
        {
            auto sql = inspect.db.prepare("PRAGMA user_version");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 1);
        }
        {
            auto sql = inspect.db.prepare("SELECT count(*) FROM sqlite_master WHERE name LIKE 'connections%'");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT seq,payload,acked_ms FROM events ORDER BY seq");
            NT_VERIFY(sql.has_value());
            auto r1 = sql->step();
            NT_VERIFY(r1.has_value() && *r1);
            NT_COMPARE(sql->columnInt(0), 4);
            NT_COMPARE(blobAsString(*sql, 1), finished);
            NT_COMPARE(sql->columnInt(2), 333);
            auto r2 = sql->step();
            NT_VERIFY(r2.has_value() && *r2);
            NT_COMPARE(sql->columnInt(0), 8);
            NT_COMPARE(blobAsString(*sql, 1), progress);
            NT_VERIFY(sql->columnIsNull(2));
            auto r3 = sql->step();
            NT_VERIFY(r3.has_value() && !*r3);
        }
        {
            auto sql = inspect.db.prepare("SELECT seq FROM sqlite_sequence WHERE name='events'");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 100);
        }
        NT_VERIFY(inspect.exec("DROP TRIGGER fault_recovery"));
    }
    NT_VERIFY(migration.initialize()->ok);
    const auto pending = migration.pending("example.a");
    NT_COMPARE(pending->events.size(), std::size_t{2});
    NT_COMPARE(pending->events.front().sequence, std::int64_t{8});
    NT_COMPARE(pending->events.back().sequence, std::int64_t{101});
    const auto terminal = pending->events.back().data;
    NT_COMPARE(nj::getInt(terminal, "event_seq"), 5);
    NT_COMPARE(nj::getString(terminal, "reason"), std::string("interrupted"));
    NT_COMPARE(nj::getInt(terminal, "audible_ms"), 444);
    NT_VERIFY(nj::getBool(terminal, "recovered"));
    NT_VERIFY(!terminal.contains("connection"));
    {
        Connection inspect(path);
        NT_VERIFY(inspect.open());
        {
            auto sql = inspect.db.prepare("PRAGMA user_version");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), ExtensionOutbox::currentSchemaVersion);
            NT_COMPARE(ExtensionOutbox::currentSchemaVersion, 5);
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,acked_ms FROM events WHERE seq=4");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(blobAsString(*sql, 0), finished);
            NT_COMPARE(sql->columnInt(1), 333);
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,acked_ms FROM events WHERE seq=8");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(blobAsString(*sql, 0), progress);
            NT_VERIFY(sql->columnIsNull(1));
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,ended FROM sessions WHERE session='finished'");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(blobAsString(*sql, 0), finished);
            NT_VERIFY(sql->columnInt(1) != 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,ended FROM sessions WHERE session='open'");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            const auto parsed = nj::parseJson(blobAsString(*sql, 0));
            NT_COMPARE((parsed && parsed->is_object()) ? *parsed : nj::Json::object(), terminal);
            NT_VERIFY(sql->columnInt(1) != 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT count(*) FROM connections");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 0);
        }
    }
    NT_VERIFY(migration.append("example.a", sessionEvent("fresh", 1))->ok);
    const auto afterFresh = migration.pending("example.a");
    NT_COMPARE(afterFresh->events.back().sequence, std::int64_t{102});
    NT_VERIFY(migration.close());
    Box again(path);
    NT_VERIFY(again.initialize()->ok);
    const auto reopened = again.pending("example.a");
    NT_COMPARE(reopened->events.size(), std::size_t{3});
    NT_COMPARE(reopened->events.at(1).data, terminal);
}

// Schema 2 -> 3 migration preserves stored connections, unacknowledged events,
// and enriches schema 3 columns (connection/occurrence/lease/listen correlation).
    void schemaTwoMigrationPreservesConnectionsAndEnrichesEvents()
{
    nt::TempDir directory("muzaiten-outbox-s2-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    const std::string priorPayload = nj::Json{
        {"session", "s2"},
        {"event_seq", 1},
        {"kind", "started"},
        {"connection", "conn-alpha"},
        {"generation", 2},
        {"occurrence", "occurrence_01h00000000000000000000000"},
        {"lease", "lease-42"},
        {"item", "item-1"},
        {"at_ms", 1000},
        {"audible_ms", 0},
    }.dump();
    {
        Connection v2(path);
        NT_VERIFY(v2.open());
        NT_VERIFY(v2.exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))"));
        NT_VERIFY(v2.exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"));
        NT_VERIFY(v2.exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))"));
        NT_VERIFY(v2.exec("CREATE TABLE connections (id TEXT PRIMARY KEY NOT NULL, extension_id TEXT NOT NULL, fingerprint BLOB NOT NULL, account_hash BLOB NOT NULL, generation INTEGER NOT NULL, retired INTEGER NOT NULL DEFAULT 0, pending INTEGER, unknown INTEGER, wake_ms INTEGER)"));
        NT_VERIFY(v2.exec("CREATE UNIQUE INDEX connections_current ON connections(extension_id) WHERE retired=0"));
        NT_VERIFY(v2.exec("PRAGMA user_version=2"));
        {
            auto sql = v2.db.prepare("INSERT INTO events(seq,extension_id,session,event_seq,payload,created_ms,acked_ms) VALUES(12,'example.a','s2',1,?,1000,NULL)");
            NT_VERIFY(sql.has_value());
            NT_VERIFY(bindBlobString(*sql, 1, priorPayload));
            NT_VERIFY(sql->exec().has_value());
        }
        {
            auto sql = v2.db.prepare("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES('example.a','s2',1,?,1)");
            NT_VERIFY(sql.has_value());
            NT_VERIFY(bindBlobString(*sql, 1, priorPayload));
            NT_VERIFY(sql->exec().has_value());
        }
        {
            auto sql = v2.db.prepare("INSERT INTO connections(id,extension_id,fingerprint,account_hash,generation,retired,pending,unknown,wake_ms) VALUES('conn-alpha','example.a',?,?,2,0,1,0,NULL)");
            NT_VERIFY(sql.has_value());
            NT_VERIFY(bindBlobString(*sql, 1, "fp"));
            NT_VERIFY(bindBlobString(*sql, 2, "acct"));
            NT_VERIFY(sql->exec().has_value());
        }
    }

    Box migrated(path);
    NT_VERIFY(migrated.initialize()->ok);
    const auto pending = migrated.pending("example.a");
    NT_VERIFY(pending->error.empty());
    NT_COMPARE(pending->events.size(), std::size_t{1});
    NT_COMPARE(pending->events.front().sequence, std::int64_t{12});
    NT_COMPARE(pending->events.front().connectionId, std::string("conn-alpha"));
    NT_COMPARE(pending->events.front().connectionGeneration, std::int64_t{2});
    NT_COMPARE(pending->events.front().occurrenceId, std::string("occurrence_01h00000000000000000000000"));
    NT_COMPARE(pending->events.front().leaseId, std::string("lease-42"));

    // Connection-scoped pending query delivers only matching connection events.
    auto scoped = std::make_shared<Pending>();
    migrated.outbox->pendingForConnection("example.a", "conn-beta", false, 0, 32,
        [scoped](std::vector<ExtensionOutboxEvent> events, std::string error) {
            scoped->events = std::move(events);
            scoped->error = std::move(error);
            scoped->done = true;
        });
    awaitCallback([&] { return scoped->done; });
    NT_VERIFY(scoped->error.empty());
    NT_VERIFY(scoped->events.empty());

    auto matching = std::make_shared<Pending>();
    migrated.outbox->pendingForConnection("example.a", "conn-alpha", false, 0, 32,
        [matching](std::vector<ExtensionOutboxEvent> events, std::string error) {
            matching->events = std::move(events);
            matching->error = std::move(error);
            matching->done = true;
        });
    awaitCallback([&] { return matching->done; });
    NT_VERIFY(matching->error.empty());
    NT_COMPARE(matching->events.size(), std::size_t{1});
    NT_COMPARE(matching->events.front().sequence, std::int64_t{12});

    NT_VERIFY(migrated.close());
    Connection inspect(path);
    NT_VERIFY(inspect.open());
    {
        auto sql = inspect.db.prepare("PRAGMA user_version");
        NT_VERIFY(sql.has_value());
        auto r = sql->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(sql->columnInt(0), ExtensionOutbox::currentSchemaVersion);
    }
    {
        auto sql = inspect.db.prepare("SELECT count(*) FROM connections WHERE id='conn-alpha'");
        NT_VERIFY(sql.has_value());
        auto r = sql->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(sql->columnInt(0), 1);
    }
}

// Negative control: a faulty migration that drops an unacknowledged row MUST
// fail verification and roll back completely, leaving the prior schema-1 store
// untouched and every unacknowledged row intact.
    void faultyMigrationDroppingUnackedRowsFailsAndRollsBack()
{
    nt::TempDir directory("muzaiten-outbox-faultmig-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    const std::string unacked = sessionEvent("keep-me", 1, "ended").dump();
    {
        Connection v1(path);
        NT_VERIFY(v1.open());
        NT_VERIFY(v1.exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))"));
        NT_VERIFY(v1.exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"));
        NT_VERIFY(v1.exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))"));
        NT_VERIFY(v1.exec("PRAGMA user_version=1"));
        {
            auto sql = v1.db.prepare("INSERT INTO events(seq,extension_id,session,event_seq,payload,created_ms,acked_ms) VALUES(7,'example.a','keep-me',1,?,100,NULL)");
            NT_VERIFY(sql.has_value());
            NT_VERIFY(bindBlobString(*sql, 1, unacked));
            NT_VERIFY(sql->exec().has_value());
        }
        {
            auto sql = v1.db.prepare("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES('example.a','keep-me',1,?,1)");
            NT_VERIFY(sql.has_value());
            NT_VERIFY(bindBlobString(*sql, 1, unacked));
            NT_VERIFY(sql->exec().has_value());
        }
    }

    for (const std::string &fault : {std::string("DELETE FROM events WHERE seq=7"),
                                     std::string("UPDATE events SET discarded_ms=1 WHERE seq=7"),
                                     std::string("UPDATE events SET hidden_ms=1 WHERE seq=7")}) {
        Box faulty(path);
        faulty.outbox->setMigrationTestHook([fault](nj::SqliteDb &db) {
            return db.exec(fault).has_value();
        });
        const auto init = faulty.initialize();
        NT_VERIFY(init->done && !init->ok);
        NT_VERIFY(containsCaseInsensitive(init->error, "unacknowledged"));
        NT_VERIFY(faulty.close());
    }

    // Verify rollback left schema 1 and row 7 completely intact.
    {
        Connection inspect(path);
        NT_VERIFY(inspect.open());
        {
            auto sql = inspect.db.prepare("PRAGMA user_version");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 1);
        }
        {
            auto sql = inspect.db.prepare("SELECT seq,payload,acked_ms FROM events");
            NT_VERIFY(sql.has_value());
            auto r = sql->step();
            NT_VERIFY(r.has_value() && *r);
            NT_COMPARE(sql->columnInt(0), 7);
            NT_COMPARE(blobAsString(*sql, 1), unacked);
            NT_VERIFY(sql->columnIsNull(2));
            auto r2 = sql->step();
            NT_VERIFY(r2.has_value() && !*r2);
        }
    }

    // A healthy migration subsequently succeeds and preserves row 7.
    Box healthy(path);
    NT_VERIFY(healthy.initialize()->ok);
    const auto pending = healthy.pending("example.a");
    NT_COMPARE(pending->events.size(), std::size_t{1});
    NT_COMPARE(pending->events.front().sequence, std::int64_t{7});
}

// Listen-to-outbox-session correlation is durable, idempotent for the same
// listen ID, and rejects a conflicting listen ID for the same playback session.
    void sessionListenCorrelationIsIdempotentAndRejectsConflict()
{
    nt::TempDir directory("muzaiten-outbox-corr-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box box(path);
    NT_VERIFY(box.initialize()->ok);

    const auto correlate = [&](const std::string &listenId, const std::string &connection = "conn-1") {
        auto done = std::make_shared<Completion>();
        box.outbox->correlateListen({"example.a", "sess-1", listenId,
            "recording_01h00000000000000000000000",
            "occurrence_01h00000000000000000000000",
            connection, 5000},
            [done](bool ok, std::string err) {
                done->ok = ok;
                done->error = std::move(err);
                done->done = true;
            });
        awaitCallback([&] { return done->done; });
        return done;
    };
    NT_VERIFY(correlate("listen_01h00000000000000000000001")->ok);
    // Exact replay is idempotent (prevents double-counting).
    NT_VERIFY(correlate("listen_01h00000000000000000000001")->ok);
    // Conflicting listen ID for the same session is refused.
    const auto conflict = correlate("listen_01h00000000000000000000002");
    NT_VERIFY(!conflict->ok);
    NT_COMPARE(conflict->error, std::string("listen_correlation_conflict"));
    const auto wrongAccount = correlate("listen_01h00000000000000000000001", "conn-2");
    NT_VERIFY(!wrongAccount->ok);
    NT_COMPARE(wrongAccount->error, std::string("listen_correlation_conflict"));
    NT_VERIFY(box.close());

    Box reopened(path);
    NT_VERIFY(reopened.initialize()->ok);
    struct Lookup {
        bool done = false;
        std::optional<ExtensionSessionListen> value;
        std::string error;
    };
    auto lookup = std::make_shared<Lookup>();
    reopened.outbox->listenForSession("example.a", "sess-1",
        [lookup](std::optional<ExtensionSessionListen> value, std::string err) {
            lookup->value = std::move(value);
            lookup->error = std::move(err);
            lookup->done = true;
        });
    awaitCallback([&] { return lookup->done; });
    NT_VERIFY(lookup->error.empty());
    NT_VERIFY(lookup->value.has_value());
    NT_COMPARE(lookup->value->listenId, std::string("listen_01h00000000000000000000001"));
    NT_COMPARE(lookup->value->connectionId, std::string("conn-1"));
}

    void migrateFingerprintPreservesConnectionIdAndBumpsGeneration()
{
    nt::TempDir directory("muzaiten-outbox-migfp-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    Box box(path);
    NT_VERIFY(box.initialize()->ok);

    struct ConnRes {
        bool done = false;
        std::vector<ExtensionStoredConnection> rows;
        std::string code;
    };
    auto runConn = [&](ExtensionConnectionOperation op) {
        auto res = std::make_shared<ConnRes>();
        box.outbox->connections(std::move(op), [res](std::vector<ExtensionStoredConnection> rows, std::string code) {
            res->rows = std::move(rows);
            res->code = std::move(code);
            res->done = true;
        });
        awaitCallback([&] { return res->done; });
        return res;
    };

    ExtensionConnectionOperation openOp;
    openOp.kind = ExtensionConnectionOperation::Kind::Open;
    openOp.extension = "org.muzaiten.ytm";
    openOp.fingerprint = "old-fp-hash";
    openOp.accountHash = "acct-hash";
    const auto opened = runConn(openOp);
    NT_VERIFY(opened->code.empty());
    NT_COMPARE(opened->rows.size(), std::size_t{1});
    const auto origRef = opened->rows.front().status.ref;
    NT_COMPARE(origRef.generation, std::int64_t{1});

    ExtensionConnectionOperation migrateOp;
    migrateOp.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    migrateOp.extension = openOp.extension;
    migrateOp.fingerprint = "old-fp-hash";
    migrateOp.newFingerprint = "new-fp-hash";
    migrateOp.ref = origRef;
    const auto migrated = runConn(migrateOp);
    NT_VERIFY(migrated->code.empty());
    NT_COMPARE(migrated->rows.size(), std::size_t{1});
    NT_COMPARE(migrated->rows.front().status.ref.id, origRef.id);
    NT_COMPARE(migrated->rows.front().status.ref.generation, std::int64_t{2});
    NT_COMPARE(migrated->rows.front().fingerprint, std::string("new-fp-hash"));
    NT_COMPARE(migrated->rows.front().credentialFingerprint, openOp.fingerprint);
    {
        const auto replay = runConn(openOp);
        NT_COMPARE(replay->code, std::string("stale_connection"));
    }
    openOp.fingerprint = migrateOp.newFingerprint;
    openOp.accountHash = "different-account";
    {
        const auto wrongAcct = runConn(openOp);
        NT_COMPARE(wrongAcct->code, std::string("stale_connection"));
    }
    NT_VERIFY(!migrated->rows.front().status.retired);

    // Replaying with stale generation/old fingerprint is cleanly rejected.
    const auto stale = runConn(migrateOp);
    NT_COMPARE(stale->code, std::string("stale_connection"));
}

// Refusal of a newer operational schema happens before switching a real
// database to WAL, changing bytes, or recovering sessions.
    void newerStoreIsRefusedWithoutChangingItsJournalMode()
{
    nt::TempDir directory("muzaiten-outbox-newer-");
    NT_VERIFY(directory.isValid());
    const fs::path path = directory.filePath("extensions.sqlite");
    {
        Connection newer(path);
        NT_VERIFY(newer.open());
        NT_VERIFY(newer.exec("PRAGMA user_version=6"));
        NT_VERIFY(newer.exec("CREATE TABLE sentinel (value BLOB)"));
        NT_VERIFY(newer.exec("INSERT INTO sentinel VALUES (X'000102')"));
    }
    const auto bytes = nt::readFileBytes(path);
    NT_VERIFY(bytes.has_value());
    Box box(path);
    NT_VERIFY(!box.initialize()->ok);
    NT_VERIFY(box.close());
    const auto afterBytes = nt::readFileBytes(path);
    NT_VERIFY(afterBytes.has_value());
    NT_COMPARE(*afterBytes, *bytes);
    NT_VERIFY(!nt::fileExists(fs::path(path.string() + "-wal")));
    Connection inspect(path);
    NT_VERIFY(inspect.open());
    {
        auto sql = inspect.db.prepare("PRAGMA journal_mode");
        NT_VERIFY(sql.has_value());
        auto r = sql->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(sql->columnText(0), std::string("delete"));
    }
}

// Claim: a failed non-start outbox append (paused or ended) is retained in
// order, retried before later events for the session, and delivered with its
// real reason and audible_ms once storage recovers, without synthesizing a
// recovered ended event on restart.
    void failedNonStartAppendsAreRetriedInOrderAndRecover()
{
    const std::string id = "example.retry";
    const std::string sessionId = "retry-session-1";
    HostFixture fx;
    NT_VERIFY(fx.directory.isValid());
    NT_VERIFY(fx.add(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.host->setEnabled(id, true));

    const std::int64_t baseMs = nowEpochMs();
    auto admitted = std::make_shared<std::optional<bool>>();
    fx.host->resolver().admitPlayback(
        makePlaybackEvent(id, sessionId, 1, PlaybackSessionEvent::Kind::Started, baseMs, 0, 0),
        [admitted](bool ok, std::string) { *admitted = ok; });
    NT_VERIFY(nt::waitFor([admitted] { return admitted->has_value(); }, 5000));
    NT_VERIFY(admitted->value());
    NT_VERIFY(nt::waitFor([&] { return fx.acceptedEvents(id).size() == 1; }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &status : fx.host->extensions()) {
            if (status.id == id) return status.outboxBacklog == 0;
        }
        return false;
    }, 5000));

    // Inject an append failure on paused events. Later events for the same
    // session must queue behind paused and never commit ahead of it.
    NT_VERIFY(fx.execOutbox(
        "CREATE TRIGGER fail_paused BEFORE INSERT ON events "
        "WHEN json_extract(NEW.payload,'$.kind')='paused' "
        "BEGIN SELECT RAISE(ABORT,'injected paused fault'); END"));

    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 2, PlaybackSessionEvent::Kind::Paused, baseMs + 1000, 5000, 5000));
    NT_VERIFY(nt::waitFor([&] { return !fx.host->isStorageHealthy(); }, 5000));
    NT_VERIFY(!fx.host->canAdmitReportablePlayback(id));

    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 3, PlaybackSessionEvent::Kind::Resumed, baseMs + 2000, 5000, 5000));
    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 4, PlaybackSessionEvent::Kind::Progress, baseMs + 6000, 9000, 9000));
    NT_WAIT(80);
    NT_COMPARE(fx.outboxEvents(id).size(), std::size_t{1});
    NT_VERIFY(!fx.host->isStorageHealthy());

    // Recover paused writes while injecting a failure on ended writes.
    NT_VERIFY(fx.execOutbox("DROP TRIGGER fail_paused"));
    NT_VERIFY(fx.execOutbox(
        "CREATE TRIGGER fail_ended BEFORE INSERT ON events "
        "WHEN json_extract(NEW.payload,'$.kind')='ended' "
        "BEGIN SELECT RAISE(ABORT,'injected ended fault'); END"));

    fx.host->recordSessionEvent(makePlaybackEvent(
        id, sessionId, 5, PlaybackSessionEvent::Kind::Ended, baseMs + 10000, 15000, 14321,
        PlaybackSessionEvent::EndReason::Natural));

    NT_VERIFY(nt::waitFor([&] { return fx.outboxEvents(id).size() == 4; }, 5000));
    NT_WAIT(80);
    NT_COMPARE(fx.outboxEvents(id).size(), std::size_t{4});
    NT_VERIFY(!fx.host->isStorageHealthy());
    {
        Connection inspect(fx.paths.outboxPath);
        NT_VERIFY(inspect.open());
        auto query = inspect.db.prepare("SELECT event_seq, ended FROM sessions WHERE session='retry-session-1'");
        NT_VERIFY(query.has_value());
        auto r = query->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(query->columnInt(0), 4);
        NT_COMPARE(query->columnInt(1), 0);
    }

    // Recover storage completely; the retained ended event must commit and
    // every event must deliver to the helper in exact order.
    NT_VERIFY(fx.execOutbox("DROP TRIGGER fail_ended"));
    NT_VERIFY(nt::waitFor([&] { return fx.host->isStorageHealthy(); }, 5000));
    NT_VERIFY(fx.host->canAdmitReportablePlayback(id));
    NT_VERIFY(nt::waitFor([&] { return fx.acceptedEvents(id).size() == 5; }, 5000));
    NT_VERIFY(nt::waitFor([&] {
        for (const auto &status : fx.host->extensions()) {
            if (status.id == id) return status.outboxBacklog == 0;
        }
        return false;
    }, 5000));

    const auto stored = fx.outboxEvents(id);
    NT_COMPARE(stored.size(), std::size_t{5});
    const std::vector<std::string> expectedKinds{"started", "paused", "resumed", "progress", "ended"};
    std::vector<std::int64_t> expectedSeqs;
    for (std::size_t i = 0; i < 5; ++i) {
        expectedSeqs.push_back(stored[i].first);
        NT_COMPARE(nj::getInt(stored[i].second, "event_seq"), static_cast<int>(i + 1));
        NT_COMPARE(nj::getString(stored[i].second, "kind"), expectedKinds[i]);
    }
    const auto accepted = fx.acceptedEvents(id);
    NT_COMPARE(accepted.size(), std::size_t{5});
    for (std::size_t i = 0; i < 5; ++i) {
        NT_COMPARE(nj::getInt(accepted[i], "event_seq"), static_cast<int>(i + 1));
        NT_COMPARE(nj::getString(accepted[i], "kind"), expectedKinds[i]);
    }
    NT_COMPARE(fx.receiptSequences(id), expectedSeqs);
    const auto &terminal = accepted.back();
    NT_COMPARE(nj::getString(terminal, "reason"), std::string("natural"));
    NT_COMPARE(nj::getInt64(terminal, "audible_ms"), std::int64_t{14321});
    NT_COMPARE(nj::getInt64(terminal, "position_ms"), std::int64_t{15000});
    NT_VERIFY(!nj::getBool(terminal, "recovered"));

    const auto clean = fx.close();
    NT_VERIFY(clean.has_value() && *clean);

    // Reopening the outbox must not synthesize a recovered ended event because
    // the real terminal event committed and closed the session row.
    Box reopened(fx.paths.outboxPath);
    NT_VERIFY(reopened.initialize()->ok);
    NT_VERIFY(reopened.pending(id)->events.empty());
    NT_COMPARE(fx.outboxEvents(id).size(), std::size_t{5});
}

// Claim: when storage stays failed through shutdown and a terminal ended event
// cannot be committed, the session remains open so restart recovery reports
// the last durably checkpointed state.
    void unrecoveredEndedAppendKeepsSessionOpenForRestartRecovery()
{
    const std::string id = "example.unrecovered";
    const std::string sessionId = "unrecovered-session-1";
    HostFixture fx;
    NT_VERIFY(fx.directory.isValid());
    NT_VERIFY(fx.add(id));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.host->setEnabled(id, true));

    const std::int64_t baseMs = nowEpochMs();
    auto admitted = std::make_shared<std::optional<bool>>();
    fx.host->resolver().admitPlayback(
        makePlaybackEvent(id, sessionId, 1, PlaybackSessionEvent::Kind::Started, baseMs, 0, 0),
        [admitted](bool ok, std::string) { *admitted = ok; });
    NT_VERIFY(nt::waitFor([admitted] { return admitted->has_value() && admitted->value(); }, 5000));
    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 2, PlaybackSessionEvent::Kind::Progress, baseMs + 5000, 7777, 7777));
    NT_VERIFY(nt::waitFor([&] { return fx.acceptedEvents(id).size() == 2; }, 5000));

    NT_VERIFY(fx.execOutbox(
        "CREATE TRIGGER fail_ended BEFORE INSERT ON events "
        "WHEN json_extract(NEW.payload,'$.kind')='ended' "
        "BEGIN SELECT RAISE(ABORT,'persistent ended fault'); END"));

    fx.host->recordSessionEvent(makePlaybackEvent(
        id, sessionId, 3, PlaybackSessionEvent::Kind::Ended, baseMs + 10000, 12000, 12000,
        PlaybackSessionEvent::EndReason::Natural));
    NT_VERIFY(nt::waitFor([&] { return !fx.host->isStorageHealthy(); }, 5000));
    NT_VERIFY(!fx.host->canAdmitReportablePlayback(id));

    const auto clean = fx.close(std::chrono::milliseconds(1000));
    NT_VERIFY(clean.has_value());
    NT_VERIFY(!*clean);

    NT_VERIFY(fx.execOutbox("DROP TRIGGER fail_ended"));
    {
        Connection inspect(fx.paths.outboxPath);
        NT_VERIFY(inspect.open());
        auto query = inspect.db.prepare("SELECT event_seq, ended FROM sessions WHERE session='unrecovered-session-1'");
        NT_VERIFY(query.has_value());
        auto r = query->step();
        NT_VERIFY(r.has_value() && *r);
        NT_COMPARE(query->columnInt(0), 2);
        NT_COMPARE(query->columnInt(1), 0);
    }

    Box recovered(fx.paths.outboxPath);
    NT_VERIFY(recovered.initialize()->ok);
    const auto pending = recovered.pending(id);
    NT_VERIFY(pending->error.empty());
    NT_COMPARE(pending->events.size(), std::size_t{1});
    const auto &terminal = pending->events.front().data;
    NT_COMPARE(nj::getInt(terminal, "event_seq"), 3);
    NT_COMPARE(nj::getString(terminal, "kind"), std::string("ended"));
    NT_COMPARE(nj::getString(terminal, "reason"), std::string("interrupted"));
    NT_VERIFY(nj::getBool(terminal, "recovered"));
    NT_COMPARE(nj::getInt64(terminal, "audible_ms"), std::int64_t{7777});
}

};

NT_MAIN(ExtensionOutboxTest)
