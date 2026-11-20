#include "domain/DomainCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>
#include <sqlite3.h>

#include <chrono>
#include <iostream>
#include <mutex>
#include <semaphore>
#include <set>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {


template<class T>
T take(CoreResult<T> result)
{
    if (!result) throw result.error();
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

void require(bool test, const char *message)
{
    if (!test) throw std::runtime_error(message);
}

template<class T, class Start>
T await(Start start)
{
    QEventLoop loop;
    std::optional<T> value;
    start([&](T reply) { value.emplace(std::move(reply)); loop.quit(); });
    if (!value) {
        QTimer::singleShot(8000, &loop, &QEventLoop::quit);
        loop.exec();
    }
    require(value.has_value(), "Coordinator callback did not arrive");
    return std::move(*value);
}

std::unique_ptr<DomainCoordinator> open(const HistoryPath &path, DomainOpen mode = DomainOpen::ExistingPair)
{
    std::unique_ptr<DomainCoordinator> owner;
    take(await<CoreResult<void>>([&](auto ready) {
        owner = std::make_unique<DomainCoordinator>(path, mode, std::move(ready));
    }));
    return owner;
}

void close(DomainCoordinator &owner)
{
    await<bool>([&](auto done) { owner.close([done] { done(true); }); });
}

std::optional<std::uint64_t> revision(std::string_view input)
{
    return input == "-" ? std::nullopt : std::optional<std::uint64_t>(std::stoull(std::string(input)));
}

AdmitCatalogue catalogue(std::istream &source)
{
    AdmitCatalogue batch;
    batch.carrier = Carrier::Mhm;
    for (std::string line; std::getline(source, line);) {
        const auto record = decodeRecord(buildTwinRecord(line + "\n"));
        const auto &rows = std::get<Value::Map>(record.data);
        require(rows.size() == 1, "Expected a named catalogue record");
        const auto &[name, body] = rows.front();
        batch.records.push_back({recordKind(asText(name)), encodeRecord(body)});
    }
    return batch;
}

AdmitCatalogue oneRecording(std::string_view id)
{
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "title", stringValue("Synthetic"));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
    return batch;
}

ListenCommand listen(std::string id, std::string recording, std::optional<std::uint64_t> expected,
    std::string_view utc = "1234")
{
    return {std::move(id), std::move(recording), buildTwinRecord("{\"utc\":" + std::string(utc)
        + ",\"precision\":\"millisecond\",\"anchor\":\"start\"}\n"), {}, expected};
}

void finishMeasurement();

template<class T>
T command(DomainCoordinator &owner, auto act)
{
    return take(await<CoreResult<T>>([&](auto done) {
        take(owner.submit(nullptr, std::move(act), [done = std::move(done)](CoreResult<T> result) {
            finishMeasurement();
            done(std::move(result));
        }));
    }));
}

void output(const CoreCommandOutcome &outcome)
{
    if (outcome.acceptedFrontier) std::cout << *outcome.acceptedFrontier;
    else std::cout << '-';
    std::cout << ' ' << outcome.replayed << ' ' << outcome.changed;
    for (const auto &id : outcome.revisions) std::cout << ' ' << id;
    std::cout << '\n';
}

void output(const NativeListenOutcome &outcome)
{
    std::cout << outcome.acceptedFrontier << ' ' << outcome.replayed << ' ' << outcome.id << ' ' << outcome.history << '\n';
}

enum class Control { Measure, Block, BeforeCommit, AfterCommit, FailReceipt };
Control control = Control::Measure;
std::atomic_bool active = false, entered = false;
std::binary_semaphore resume(0);
std::atomic_uint reads = 0, writes = 0, steps = 0, scans = 0, writerOpens = 0;
std::mutex writersMutex;
std::set<std::thread::id> writerThreads;

void finishMeasurement()
{
    // Measure the acknowledged single-store operation. History propagation
    // is independently measured by the paired caller.
    if (control == Control::Measure) active = false;
}

bool receipt(std::string_view sql)
{
    return sql.starts_with("INSERT INTO ops_command");
}

int instrument(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    if (sqlite3_db_readonly(db, "main") == 0) {
        const std::scoped_lock lock(writersMutex);
        ++writerOpens;
        writerThreads.insert(std::this_thread::get_id());
    }
    if (control == Control::FailReceipt)
        return sqlite3_set_authorizer(db, [](void *, int action, const char *name, const char *, const char *, const char *) {
            return active && action == SQLITE_INSERT && std::string_view(name) == "ops_command" ? SQLITE_DENY : SQLITE_OK;
        }, nullptr);
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
        [](unsigned event, void *, void *raw, void *) {
            if (!active) return 0;
            auto *statement = static_cast<sqlite3_stmt *>(raw);
            const std::string_view sql(sqlite3_sql(statement));
            if (control == Control::Block && event == SQLITE_TRACE_STMT && receipt(sql) && !entered.exchange(true))
                resume.acquire();
            if (control == Control::BeforeCommit && event == SQLITE_TRACE_PROFILE && receipt(sql)) ::_exit(71);
            if (control == Control::AfterCommit && event == SQLITE_TRACE_PROFILE && sql == "COMMIT") ::_exit(72);
            if (control == Control::Measure && event == SQLITE_TRACE_PROFILE) {
                if (sqlite3_stmt_readonly(statement)) ++reads;
                else if (!sql.starts_with("BEGIN") && sql != "COMMIT") ++writes;
                steps += static_cast<unsigned>(sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_VM_STEP, 0));
                scans += static_cast<unsigned>(sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0));
            }
            return 0;
        }, nullptr);
}

void lifecycle(DomainCoordinator &owner, const CorePath &corePath, const HistoryPath &historyPath,
    const std::string &witness)
{
    {
        const std::scoped_lock lock(writersMutex);
        require(writerOpens == 2 && writerThreads.size() == 2
            && !writerThreads.contains(std::this_thread::get_id()),
            "Ready requires one off-frontend writer on each lane");
    }
    std::optional core = take(CoreStore::open(corePath));
    std::optional history = take(HistoryStore::open(historyPath));
    const auto oldCore = take(core->installation());
    const auto oldHistory = take(history->installation());
    const auto recording = TypeId::mint("recording").format();
    const auto discarded = TypeId::mint("recording").format();
    const auto played = TypeId::mint("listen").format();
    const auto cancelled = TypeId::mint("edit").format();
    auto withdrawn = std::make_unique<QObject>();
    int completed = 0;
    bool leakedReply = false, cancelledReply = false, tickedWhileBlocked = false;
    bool historyDuringStall = false, historyReplayed = false;

    active = true;
    take(owner.submit(nullptr, CoreCommand{"first-scan", oneRecording(recording), oldCore.frontier},
        [&](CoreResult<CoreCommandOutcome> result) {
            require(take(std::move(result)).acceptedFrontier == oldCore.frontier + 1, "First scan frontier");
            ++completed;
        }));
    take(owner.submit(withdrawn.get(), CoreCommand{"second-scan", oneRecording(discarded), {}},
        [&](CoreResult<CoreCommandOutcome>) { leakedReply = true; }));
    withdrawn.reset();
    auto overflow = owner.submit(nullptr, CoreCommand{"overflow", oneRecording(recording), {}}, {});
    require(!overflow && overflow.error().code == CoreErrorCode::Busy, "Scan backpressure is not bounded");
    take(owner.submit(nullptr, CoreCommand{cancelled, EditAnnotation{oldCore.listener, recording, 11, RatingEdit{3}}, {}},
        [&](CoreResult<CoreCommandOutcome> result) {
            cancelledReply = !result && result.error().code == CoreErrorCode::Cancelled;
            ++completed;
        })).cancel();
    const auto edit = TypeId::mint("edit").format();
    take(owner.submit(nullptr, CoreCommand{edit, EditAnnotation{oldCore.listener, recording, 12, RatingEdit{13}},
        oldCore.frontier + 2}, [&](CoreResult<CoreCommandOutcome> result) {
            require(take(std::move(result)).acceptedFrontier == oldCore.frontier + 3, "Interactive command ordering");
            ++completed;
        }));

    QTimer stall;
    stall.setInterval(5);
    int ticks = 0;
    QObject::connect(&stall, &QTimer::timeout, [&] {
        if (!entered) return;
        tickedWhileBlocked = true;
        if (++ticks == 1) {
            // Use the recording visible before the blocked Core transaction.
            take(owner.submit(nullptr, listen(played, witness, oldHistory.frontier),
                [&](CoreResult<NativeListenOutcome> result) {
                    require(take(std::move(result)).acceptedFrontier == oldHistory.frontier + 1, "History stalled with Core");
                    historyDuringStall = true;
                }));
            take(owner.submit(nullptr, listen(played, witness, oldHistory.frontier),
                [&](CoreResult<NativeListenOutcome> result) {
                    const auto retry = take(std::move(result));
                    historyReplayed = retry.replayed && retry.acceptedFrontier == oldHistory.frontier + 1;
                }));
        }
        if ((ticks >= 20 && historyDuringStall && historyReplayed) || ticks == 100) {
            resume.release();
            stall.stop();
        }
    });
    stall.start();
    require(await<bool>([&](auto done) { owner.flush(nullptr, std::move(done)); }), "Flush failed");
    require(tickedWhileBlocked && historyDuringStall && historyReplayed && ticks < 100, "Frontend or separate History lane blocked");
    require(completed == 3 && cancelledReply && !leakedReply, "Lost/cancelled/accepted caller handling");
    require(!take(core->find(recording)) && take(core->installation()).frontier == oldCore.frontier,
        "Core pinned snapshot advanced");
    require(!take(history->find(played)) && take(history->installation()).frontier == oldHistory.frontier,
        "History pinned snapshot advanced");

    bool drained = false;
    take(owner.submit(nullptr, CoreCommand{"close-drain", oneRecording(recording), {}},
        [&](CoreResult<CoreCommandOutcome> result) { drained = !take(std::move(result)).changed; }));
    close(owner);
    require(drained, "Close dropped accepted work");
    require(!owner.submit(nullptr, listen(played, recording, {}), {}), "Closed owner accepted work");
    require(take(core->installation()).frontier == oldCore.frontier, "Close invalidated a pinned reader");
    try {
        auto wrong = open(historyPath);
        throw std::runtime_error("Reader-first owner startup was permitted");
    } catch (const CoreError &error) {
        require(error.code == CoreErrorCode::Busy, "Reader-first startup was not refused as busy");
    }
    core.reset();
    history.reset();
    auto newOwner = open(historyPath);
    auto current = take(CoreStore::open(corePath));
    require(writerOpens == 4, "Commands and snapshots reopened a writable connection");
    require(take(current.find(discarded)).has_value(), "Interest loss discarded a durable write");
    require(take(current.installation()).frontier == oldCore.frontier + 3, "Close/cancellation frontier differs");
    output(command<NativeListenOutcome>(*newOwner, listen(played, witness, 0)));
    std::cout << "responsive ticks " << ticks << ", flush, backpressure, pinned snapshots and close drain\n";
    close(*newOwner);
}

int run(int argc, char **argv)
{
    require(argc >= 4, "Expected root, generation, operation");
    qputenv("MUZAITEN_STATE_ROOT", argv[1]);
    const auto generation = take(GenerationId::parse(argv[2]));
    const auto profile = AppPaths::resolveProfile();
    const auto path = take(HistoryPath::checked(profile, generation));
    const auto core = take(CorePath::checked(profile, generation));
    const std::string_view op(argv[3]);
    if (op == "lifecycle") control = Control::Block;
    if (op == "before") control = Control::BeforeCommit;
    if (op == "after") control = Control::AfterCommit;
    if (op == "fault") control = Control::FailReceipt;
    require(sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument)) == SQLITE_OK, "Install SQLite probe");

    if (op == "failed-hold") {
        std::unique_ptr<DomainCoordinator> failed;
        const auto result = await<CoreResult<void>>([&](auto ready) {
            failed = std::make_unique<DomainCoordinator>(path, DomainOpen::ExistingPair, std::move(ready));
        });
        require(!result && result.error().code == CoreErrorCode::Unopened
            && result.error().detail == "History is incomplete", "Expected second-store startup failure");
        std::cout << "startup-failed" << std::endl;
        std::string line;
        std::getline(std::cin, line);
        auto recovered = open(path);
        close(*recovered);
        std::cout << "same-process-reopen\n";
        return 0;
    }

    auto owner = open(path, op == "init" ? DomainOpen::InitializePair : DomainOpen::ExistingPair);
    if (op == "init" || op == "hold" || op == "open") {
        std::cout << take(take(CoreStore::open(core)).installation()).listener << ' '
            << take(take(CoreStore::open(core)).installation()).writerOrigin << std::endl;
        if (op == "hold") {
            std::string line;
            std::getline(std::cin, line);
        }
    } else if (op == "lifecycle") {
        require(argc == 5, "Expected a held recording");
        lifecycle(*owner, core, path, argv[4]);
        return 0;
    } else {
        require(argc >= 6, "Expected command ID and frontier");
        const auto expected = revision(argv[5]);
        const auto start = std::chrono::steady_clock::now();
        active = true;
        if (op == "admit") {
            active = false;
            auto batch = catalogue(std::cin);
            active = true;
            output(command<CoreCommandOutcome>(*owner, CoreCommand{argv[4], std::move(batch), expected}));
        } else if (op == "trust") {
            require(argc == 8, "Expected origin and decision");
            const auto decision = std::string_view(argv[7]) == "grant" ? UserTrust::Grant : UserTrust::Revoke;
            output(command<CoreCommandOutcome>(*owner, CoreCommand{argv[4], SetOriginTrust{argv[6], decision}, expected}));
        } else if (op == "edit" || op == "before" || op == "after" || op == "fault") {
            if (argc == 8 && std::string_view(argv[6]) == "listen") {
                output(command<NativeListenOutcome>(*owner, listen(argv[4], argv[7], expected)));
            } else {
                require(argc == 11, "Expected listener, subject, time, kind and value");
                std::variant<RatingEdit, PreferenceEdit> edit = RatingEdit{};
                const std::string_view value(argv[10]);
                if (std::string_view(argv[9]) == "preference") {
                    edit = PreferenceEdit{value == "-" ? std::nullopt
                        : std::optional(value == "like" ? Preference::Like : Preference::Dislike)};
                } else if (value != "-") {
                    edit = RatingEdit{static_cast<unsigned>(std::stoul(argv[10]))};
                }
                output(command<CoreCommandOutcome>(*owner, CoreCommand{argv[4],
                    EditAnnotation{argv[6], argv[7], std::stoll(argv[8]), edit}, expected}));
            }
        } else if (op == "listen") {
            require(argc == 8, "Expected recording and time");
            output(command<NativeListenOutcome>(*owner, listen(argv[4], argv[6], expected, argv[7])));
        } else {
            throw std::runtime_error("Unknown coordinator probe");
        }
        active = false;
        if (qEnvironmentVariableIsSet("I56_MEASURE")) {
            std::cout << "us " << std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count()
                << " reads " << reads << " writes " << writes << " steps " << steps << " scans " << scans << '\n';
        }
    }
    close(*owner);
    return 0;
}

}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        return run(argc, argv);
    } catch (const CoreError &error) {
        std::cerr << static_cast<int>(error.code) << ' ' << error.detail << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
