#include "ProcessCoordinator.h"
#include "domain/CoreStore.h"
#include "count_caller.h"
#include "domain/SourceIndex.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/Twin.h"
#include "native/EventLoop.h"

#include <sqlite3.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <semaphore>
#include <poll.h>
#include <thread>
#include <unistd.h>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using namespace std::chrono_literals;

namespace {

template<class T>
T take(CoreResult<T> result)
{
    if (!result) throw result.error();
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

void require(bool ok, const char *message)
{
    if (!ok) throw std::runtime_error(message);
}

template<class T>
T await(auto start)
{
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    std::optional<T> value;
    start([&](T reply) { value.emplace(std::move(reply)); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(8000);
    while (!value && std::chrono::steady_clock::now() < deadline) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        loop.runOnce(static_cast<int>(std::max<long long>(1, std::min<long long>(rem, 50))));
    }
    require(value.has_value(), "Expected coordinator reply");
    return std::move(*value);
}

template<class Outcome>
Outcome submit(DomainCoordinator &owner, auto command)
{
    return take(await<CoreResult<Outcome>>([&](auto reply) {
        take(owner.submit({}, std::move(command), std::move(reply)));
    }));
}

PairedCut read(DomainCoordinator &owner, DomainCoordinator::Scan scan = {})
{
    return take(await<CoreResult<PairedCut>>([&](auto reply) {
        take(owner.readPair({}, std::move(scan), std::move(reply)));
    }));
}

MixedObservation input(std::string recording)
{
    MixedObservation observation;
    observation.catalogue.carrier = Carrier::Mhm;
    observation.requiredRecording = std::move(recording);
    for (std::string line; std::getline(std::cin, line);) {
        require(line.starts_with("c ") || line.starts_with("h "), "Expect scoped records");
        auto &items = line.front() == 'c' ? observation.catalogue.records : observation.history;
        const auto record = decodeRecord(buildTwinRecord(line.substr(2) + '\n'));
        const auto *named = get<Value::Map>(&record);
        require(named && named->size() == 1, "Expect one named record");
        const auto &[name, body] = named->front();
        items.push_back({recordKind(asText(name)), encodeRecord(body)});
    }
    return observation;
}

std::string fault;
std::atomic_bool stallPins{false};
std::atomic_bool failFirstPin{false};
std::atomic_bool failSecondPin{false};
bool refusePropagation = false;
std::atomic_bool atSecondPin{false};
std::atomic_bool atIntent{false}, pauseDerived{false}, atDerived{false};
std::string_view pauseIntent;
std::atomic_uint64_t scans{0}, steps{0}, pageHits{0}, pageMisses{0};
bool countCost = false;
std::atomic_uint openConnections{0};
std::binary_semaphore pin(0);
std::binary_semaphore continueIntent(0), continueDerived(0);
std::atomic_bool pausePortableStage{false}, atPortableStage{false};
std::binary_semaphore continuePortableStage(0);

int instrument(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    if (refusePropagation && sqlite3_db_readonly(db, "main") == 0)
        sqlite3_set_authorizer(db, [](void *, int action, const char *object, const char *, const char *, const char *) {
            return action == SQLITE_INSERT && std::string_view(object) == "ops_pair_receipt" ? SQLITE_DENY : SQLITE_OK;
        }, nullptr);
    if (sqlite3_db_readonly(db, "main") == 1)
        sqlite3_set_authorizer(db, [](void *, int action, const char *object, const char *, const char *, const char *) {
            if (action != SQLITE_READ) return SQLITE_OK;
            const std::string_view table(object);
            return (failFirstPin && table == "core_meta") || (failSecondPin && table == "history_meta")
                ? SQLITE_DENY : SQLITE_OK;
        }, nullptr);
    ++openConnections;
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE | SQLITE_TRACE_CLOSE,
        [](unsigned event, void *context, void *raw, void *) {
            if (event == SQLITE_TRACE_CLOSE) {
                --openConnections;
                return 0;
            }
            static thread_local std::string_view phase;
            auto *connection = static_cast<sqlite3 *>(context);
            auto *statement = static_cast<sqlite3_stmt *>(raw);
            const std::string_view sql(sqlite3_sql(statement));
            if (stallPins && sqlite3_db_readonly(connection, "main") == 1 && event == SQLITE_TRACE_STMT
                && sql == "BEGIN" && std::string_view(sqlite3_db_filename(connection, "main")).ends_with("/history.sqlite")
                && !atSecondPin.exchange(true))
                pin.acquire();
            if (event == SQLITE_TRACE_STMT && (!fault.empty() || !pauseIntent.empty())) {
                if (sql.starts_with("INSERT INTO ops_pair_event")) phase = "intent";
                if (sql.starts_with("INSERT INTO ops_portable_import")) phase = "portable";
                if (sql.starts_with("INSERT INTO ops_pair_receipt")) phase = "history";
                if (sql.starts_with("UPDATE ops_pair_event SET state")) phase = "complete";
                if (sql.starts_with("UPDATE history_count_cut SET sequence")) phase = "derived";
                if (sql == "ROLLBACK") phase = {};
            }
            if (event == SQLITE_TRACE_PROFILE) {
                scans += static_cast<unsigned>(sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0));
                steps += static_cast<unsigned>(sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_VM_STEP, 0));
                if (countCost) {
                    int hits = 0, misses = 0, high = 0;
                    sqlite3_db_status(connection, SQLITE_DBSTATUS_CACHE_HIT, &hits, &high, 1);
                    sqlite3_db_status(connection, SQLITE_DBSTATUS_CACHE_MISS, &misses, &high, 1);
                    pageHits += static_cast<unsigned>(hits);
                    pageMisses += static_cast<unsigned>(misses);
                }
            }
            if (event == SQLITE_TRACE_PROFILE && pausePortableStage &&
                sql.starts_with("INSERT INTO incoming") && !atPortableStage.exchange(true))
                continuePortableStage.acquire();
            if (event == SQLITE_TRACE_PROFILE && pauseDerived &&
                sql.starts_with("UPDATE history_count_cut SET sequence")) {
                atDerived = true;
                continueDerived.acquire();
            }
            if (!phase.empty() && sql == "COMMIT") {
                const bool before = event == SQLITE_TRACE_STMT && fault == std::string(phase) + "-before";
                const bool after = event == SQLITE_TRACE_PROFILE && sqlite3_get_autocommit(connection)
                    && fault == std::string(phase) + "-after";
                if (before || after) {
                    constexpr std::string_view hit = "transaction-boundary\n";
                    if (::write(STDOUT_FILENO, hit.data(), hit.size()) < 0) ::_exit(74);
                    ::kill(::getpid(), SIGKILL);
                    ::_exit(75);
                }
                if (phase == "intent" && event == SQLITE_TRACE_PROFILE && pauseIntent == "late") {
                    atIntent = true;
                    continueIntent.acquire();
                }
                if (event == SQLITE_TRACE_PROFILE) phase = {};
            }
            if (event == SQLITE_TRACE_PROFILE && sql.starts_with("INSERT INTO ops_pair_event") && pauseIntent == "early") {
                atIntent = true;
                continueIntent.acquire();
            }
            return 0;
        }, db);
}

void print(const PairedCut &cut)
{
    std::cout << "cut " << cut.coreFrontier << ' ' << cut.historyFrontier << ' ' << cut.admitted << ' '
        << cut.settled << ' ' << cut.applied << ' ' << cut.quarantined << ' ' << cut.complete() << '\n';
    if (cut.firstQuarantine) std::cout << "quarantine " << *cut.firstQuarantine << '\n';
}

void print(const CrossStoreOutcome &result)
{
    std::cout << "cross " << result.sequence << ' ' << result.coreFrontier << ' ' << result.historyFrontier
        << ' ' << result.coreChanged << ' ' << result.historyChanged << ' ' << result.replayed << '\n';
    if (result.quarantine) std::cout << "quarantine " << *result.quarantine << '\n';
}

void race(DomainCoordinator &owner, const std::string &oldRecording, const std::string &oldListen,
    const std::string &newRecording, const std::string &newListen)
{
    std::binary_semaphore finishScan(0);
    bool pinnedFacts = false;
    auto artist = object();
    setMember(artist, "id", stringValue(newRecording));
    AdmitCatalogue batch;
    batch.records.push_back({RecordKind::Artist, encodeRecord(artist)});
    const auto at = buildTwinRecord("{\"utc\":1234,\"anchor\":\"start\",\"precision\":\"millisecond\"}\n");
    const auto micros = [](auto duration) {
        return std::chrono::duration_cast<std::chrono::microseconds>(duration).count();
    };

    auto &mainLoop = muzaiten::native::EventLoop::requireCurrent();
    muzaiten::native::NativeTimer timer;
    timer.setInterval(1);
    bool submitted = false, pinReleased = false, escaped = false;
    unsigned committed = 0;
    auto submittedAt = std::chrono::steady_clock::now();
    auto releasedAt = submittedAt;
    std::jthread driver([&] {
        struct pollfd inputFd {STDIN_FILENO, POLLIN, 0};
        if (::poll(&inputFd, 1, 5000) > 0) {
            std::string line;
            std::getline(std::cin, line);
        }
        finishScan.release();
    });
    const auto wrote = [&](auto result) {
        take(std::move(result));
        if (++committed == 2) {
            std::cout << "written " << micros(releasedAt - submittedAt) << ' '
                << micros(std::chrono::steady_clock::now() - submittedAt) << std::endl;
        }
    };
    timer.onTimeout([&] {
        if (!submitted && atSecondPin) {
            submitted = true;
            submittedAt = std::chrono::steady_clock::now();
            take(owner.submit({}, CoreCommand{"post-cut-core", std::move(batch), {}}, wrote));
            take(owner.submit({}, ListenCommand{newListen, oldRecording, at, {}, {}}, wrote));
            return;
        }
        if (submitted && !pinReleased && std::chrono::steady_clock::now() - submittedAt > 25ms) {
            escaped = committed != 0;
            releasedAt = std::chrono::steady_clock::now();
            pinReleased = true;
            pin.release();
            timer.stop();
        }
    });
    timer.start();
    std::vector<int> queuedOrder;
    int queuedCompleted = 0;
    bool queuedCancelledOk = false;
    bool queuedPostCutObserved = true;
    constexpr int maxQueuedReads = 16;
    const auto cut = take(await<CoreResult<PairedCut>>([&](auto done) {
        take(owner.readPair({}, [&](const PairedRead &pair, const auto &stop) -> CoreResult<void> {
            mainLoop.post([&] {
                for (int i = 0; i < maxQueuedReads; ++i) {
                    auto req = owner.readPair({},
                        [&, i](const PairedRead &queuedPair, const auto &) -> CoreResult<void> {
                            queuedOrder.push_back(i);
                            if (!take(queuedPair.core.find(newRecording)) || !take(queuedPair.history.find(newListen)))
                                queuedPostCutObserved = false;
                            return {};
                        },
                        [&, i](CoreResult<PairedCut> res) {
                            if (i == 1) queuedCancelledOk = !res && res.error().code == CoreErrorCode::Cancelled;
                            else require(res.has_value(), "Queued readPair failed unexpectedly");
                            ++queuedCompleted;
                        });
                    require(req.has_value(), "Queued readPair within maxPending should be admitted");
                    if (i == 1) req->cancel();
                }
                const auto overflow = owner.readPair({}, {}, {});
                require(!overflow && overflow.error().code == CoreErrorCode::Busy,
                    "Concurrent full scan beyond pending limit should be bounded");
            });
            const auto listener = take(pair.history.installation()).listener;
            const CountSelection selection{listener, std::nullopt, "none", {}};
            const auto initial = pair.count(selection, oldRecording, stop);
            if (!initial) return std::unexpected(initial.error());
            while (!stop() && !finishScan.try_acquire_for(2ms)) {}
            pinnedFacts = take(pair.core.find(oldRecording)).has_value() && take(pair.history.find(oldListen)).has_value()
                && !take(pair.core.find(newRecording)) && !take(pair.history.find(newListen));
            const auto counts = pair.count(selection, oldRecording, stop);
            if (!counts) return std::unexpected(counts.error());
            // The pending native listen belongs to the local listener. It
            // cannot enter the count for the snapshot that preceded it.
            pinnedFacts &= counts->universe == initial->universe && counts->buckets.counted == initial->buckets.counted;
            return {};
        }, std::move(done)));
    }));
    await<bool>([&](auto done) {
        auto wait = std::make_shared<muzaiten::native::NativeTimer>();
        wait->onTimeout([&, wait, done] {
            if (queuedCompleted < maxQueuedReads) return;
            wait->stop();
            done(true);
        });
        wait->start(1);
    });
    require(queuedCancelledOk, "Cancelled queued readPair did not report Cancelled");
    require(queuedPostCutObserved, "Queued readPair did not observe post-cut commits");
    require(queuedOrder.size() == maxQueuedReads - 1, "Queued readPair skipped or duplicated a live scan");
    for (std::size_t idx = 1; idx < queuedOrder.size(); ++idx)
        require(queuedOrder[idx - 1] < queuedOrder[idx], "Queued readPair did not drain in FIFO order");
    require(pinnedFacts, "Paired scan observed a mixed or missing cut");
    require(submitted && committed == 2 && !escaped, "Write escaped the barrier before both snapshots pinned");
    print(cut);
}

void cancelCross(DomainCoordinator &owner, std::string mode, MixedObservation body)
{
    auto requester = std::make_unique<muzaiten::native::AliveGuard>();
    muzaiten::native::NativeTimer timer;
    const auto result = await<bool>([&](auto done) {
        auto request = take(owner.submit(requester->token(), CrossStoreCommand{"observation", std::move(body)}, [&, done](auto reply) {
            if (mode == "early") done(!reply && reply.error().code == CoreErrorCode::Cancelled);
            else done(reply.has_value() && !reply->quarantine);
        }));
        timer.onTimeout([&, request, done] {
            if (!atIntent) return;
            timer.stop();
            request.cancel();
            if (mode == "lost") {
                requester.reset();
                owner.close([done] { done(true); });
            }
            continueIntent.release();
        });
        timer.start(1);
    });
    require(result, "Cancellation crossed the durable-intent boundary incorrectly");
}

void countOverlap(DomainCoordinator &owner, const std::string &id, std::string_view recording,
    std::string_view listener, MixedObservation body)
{
    auto &mainLoop = muzaiten::native::EventLoop::requireCurrent();
    const CountSelection selection{listener, std::nullopt, "none", {}};
    auto written = std::make_shared<std::binary_semaphore>(0);
    auto accepted = std::make_shared<std::optional<CoreResult<CrossStoreOutcome>>>();
    std::uint64_t first = 0, pinned = 0, latest = 0;
    const auto old = read(owner, [&](const PairedRead &pair, const auto &stop) -> CoreResult<void> {
        first = take(pair.count(selection, recording, stop)).buckets.counted;
        mainLoop.post([&owner, id, body = std::move(body), written, accepted]() mutable {
            auto submitted = owner.submit({}, CrossStoreCommand{id, std::move(body)}, [written, accepted](auto result) {
                *accepted = std::move(result);
                written->release();
            });
            if (!submitted) {
                *accepted = std::unexpected(submitted.error());
                written->release();
            }
        });
        if (!written->try_acquire_for(5s))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Timed out waiting for mixed override"});
        pinned = take(pair.count(selection, recording, stop)).buckets.counted;
        return {};
    });
    require(accepted->has_value() && !take(std::move(**accepted)).quarantine, "Mixed override did not commit during count scan");
    const auto current = read(owner, [&](const PairedRead &pair, const auto &stop) -> CoreResult<void> {
        latest = take(pair.count(selection, recording, stop)).buckets.counted;
        return {};
    });
    require(old.historyFrontier < current.historyFrontier, "Override did not advance History");
    std::cout << "counts " << first << ' ' << pinned << ' ' << latest << '\n';
}

void cancelDerived(DomainCoordinator &owner, std::string listen, std::string recording, bool excluded)
{
    const auto at = buildTwinRecord("{\"utc\":1234,\"anchor\":\"start\",\"precision\":\"millisecond\"}\n");
    const auto outcome = submit<NativeListenOutcome>(owner, ListenCommand{listen, recording, at, {}, {}});
    require(!outcome.replayed, "Derived cancellation requires a new native listen");
    pauseDerived = true;
    muzaiten::native::NativeTimer timer;
    const auto cancelled = await<CoreResult<PairedCut>>([&](auto done) {
        const auto request = take(owner.readPair({}, {}, std::move(done)));
        timer.onTimeout([&, request] {
            if (!atDerived) return;
            timer.stop();
            request.cancel();
            pauseDerived = false;
            continueDerived.release();
        });
        timer.start(1);
    });
    require(!cancelled && cancelled.error().code == CoreErrorCode::Cancelled,
        "Cancelled derived work claimed a current cut");
    bool matched = false;
    const auto cut = read(owner, [&](const PairedRead &pair, const auto &stop) -> CoreResult<void> {
        const auto listener = take(pair.history.installation()).listener;
        const auto current = pair.count({listener, std::nullopt, "none", {}}, recording, stop);
        if (!current) return std::unexpected(current.error());
        matched = current->universe == 1 && current->buckets.counted == (excluded ? 0U : 1U)
            && current->buckets.excluded == (excluded ? 1U : 0U);
        return {};
    });
    require(matched && cut.historyFrontier == outcome.acceptedFrontier,
        "Retried derived work lost or duplicated the committed listen");
}

void closeWhileScanning(DomainCoordinator &owner)
{
    std::atomic_bool entered = false;
    bool sawCancellation = false;
    muzaiten::native::NativeTimer timer;
    await<bool>([&](auto done) {
        take(owner.readPair({}, [&](const PairedRead &, const auto &stop) -> CoreResult<void> {
            entered = true;
            while (!stop()) std::this_thread::sleep_for(1ms);
            sawCancellation = true;
            return {};
        }, {}));
        timer.onTimeout([&, done] {
            if (!entered) return;
            timer.stop();
            owner.close([done] { done(true); });
        });
        timer.start(1);
    });
    require(sawCancellation, "Close released the lease before an active scan returned");
}

void retryWitness(DomainCoordinator &owner, const HistoryPath &path, const std::filesystem::path &root,
    std::string_view generation, std::string listen, std::string recording)
{
    const auto witness = root / "data" / "generations" / generation / "history.sqlite.accepted";
    auto saved = witness;
    saved += ".saved";
    std::filesystem::rename(witness, saved);
    std::filesystem::create_directory(witness);
    const auto at = buildTwinRecord("{\"utc\":1234,\"anchor\":\"start\",\"precision\":\"millisecond\"}\n");
    ListenCommand command{std::move(listen), std::move(recording), at, {}, {}};
    command.association.emplace("example.native", "synthetic-session", command.recording, "synthetic-occurrence", "account-a");
    const auto failed = await<CoreResult<NativeListenOutcome>>([&](auto done) {
        take(owner.submit({}, command, std::move(done)));
    });
    std::filesystem::remove(witness);
    std::filesystem::rename(saved, witness);
    require(!failed && failed.error().code == CoreErrorCode::UnsafePath, "Expected a refused witness publication");
    const auto retry = submit<NativeListenOutcome>(owner, command);
    require(retry.replayed && retry.id == command.id, "Native retry did not recover its original act");
    {
        const auto snapshot = take(HistoryStore::open(path));
        require(!take(snapshot.nextNativeListenAssociation(retry.acceptedFrontier - 1)),
            "Association escaped the accepted History frontier");
        const auto pending = take(snapshot.nextNativeListenAssociation(retry.acceptedFrontier));
        require(pending && pending->listen == command.id && pending->scope.connection == "account-a",
            "Native retry did not recover its original association");
    }
    submit<void>(owner, RetireNativeListenAssociation{command.id});
    require(submit<NativeListenOutcome>(owner, command).replayed, "Retirement changed the exact native receipt");
    require(!take(take(HistoryStore::open(path)).nextNativeListenAssociation(retry.acceptedFrontier)),
        "An exact retry republished a retired association");
    command.association->connection = "account-b";
    const auto changed = await<CoreResult<NativeListenOutcome>>([&](auto done) {
        take(owner.submit({}, command, std::move(done)));
    });
    require(!changed && changed.error().code == CoreErrorCode::Rejected,
        "A changed association was treated as an exact retry");
    std::cout << "retried " << retry.acceptedFrontier << '\n';
}

void blockedWitness(DomainCoordinator &owner, const HistoryPath &path, const std::filesystem::path &root, std::string_view generation,
    std::string_view mode,
    const std::string &listen, const std::string &recording)
{
    const bool coreBlocked = mode == "unwitnessed-core" || mode == "retry-core-witness";
    const auto file = root / "data" / "generations" / generation
        / (coreBlocked ? "core.sqlite" : "history.sqlite");
    const std::filesystem::path witness(file.native() + ".accepted");
    const auto saved = witness.native() + ".saved";
    const auto witnessBytes = [&] {
        std::ifstream input(witness, std::ios::binary);
        require(input.good(), "Could not read the synthetic witness");
        return std::string(std::istreambuf_iterator<char>(input), {});
    };
    const auto prior = witnessBytes();
    std::filesystem::rename(witness, saved);
    std::filesystem::create_directory(witness);
    const auto at = buildTwinRecord("{\"utc\":1234,\"anchor\":\"start\",\"precision\":\"millisecond\"}\n");
    const auto unblock = [&] {
        std::filesystem::remove(witness);
        std::filesystem::rename(saved, witness);
    };
    const ListenCommand command{listen, recording, at, {}, {}};
    if (coreBlocked) {
        AdmitCatalogue batch;
        if (mode == "unwitnessed-core") {
            auto body = object();
            setMember(body, "id", stringValue(recording));
            batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
        }
        const auto unwitnessed = await<CoreResult<CoreCommandOutcome>>([&](auto done) {
            take(owner.submit({}, CoreCommand{"unwitnessed-recording", std::move(batch), {}}, std::move(done)));
        });
        require(!unwitnessed && take(take(CoreStore::open(path.corePath())).find(recording)).has_value(),
            "Core write did not commit behind the blocked witness");
        if (mode == "retry-core-witness") {
            unblock();
            require(submit<NativeListenOutcome>(owner, command).id == listen && witnessBytes() != prior,
                "Native listen acknowledged before the fenced retry published the lagging Core witness");
            return;
        }
    }
    const auto outcome = await<CoreResult<NativeListenOutcome>>([&](auto done) {
        take(owner.submit({}, command, std::move(done)));
    });
    const bool held = take(take(HistoryStore::open(path)).find(listen)).has_value();
    const auto cut = await<CoreResult<PairedCut>>([&](auto done) {
        take(owner.readPair({}, {}, std::move(done)));
    });
    unblock();
    if (mode == "unwitnessed-core")
        require(!outcome && !held, "Native listen committed against unwitnessed Core WAL");
    else
        require(!outcome && held, "Listen did not commit behind the blocked witness");
    require(!cut && cut.error().code == CoreErrorCode::UnsafePath, "Blocked witness returned a paired cut");
    if (mode == "lagging-read") {
        require(read(owner).complete(), "Unblocked paired read did not complete");
        require(witnessBytes() != prior, "Paired read returned before publishing the lagging History witness");
    }
}

int run(int argc, char **argv)
{
    require(argc >= 4, "Expected profile, generation and operation");
    ::setenv("MUZAITEN_STATE_ROOT", argv[1], 1);
    const auto generation = take(GenerationId::parse(argv[2]));
    const auto path = take(HistoryPath::checked(AppPaths::resolveProfile(), generation));
    const std::string_view op(argv[3]);
    countCost = std::getenv("MZT_COUNT_COST") != nullptr;
    if (const char *f = std::getenv("MZT_PAIR_FAULT")) fault = f;
    refusePropagation = op == "transient";
    if (op == "early-cancel") pauseIntent = "early";
    if (op == "late-cancel" || op == "lost-interest") pauseIntent = "late";
    require(sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument)) == SQLITE_OK, "Install SQLite probe");

    muzaiten::test::ProcessCoordinator owner;
    const auto openStart = std::chrono::steady_clock::now();
    take(await<CoreResult<void>>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(path,
            op == "init" ? DomainOpen::InitializePair : DomainOpen::ExistingPair, std::move(ready));
    }));
    if (countCost)
        std::cerr << "open-us " << std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - openStart).count() << '\n';
    stallPins = op == "race";
    failFirstPin = op == "failed-first-pin";
    failSecondPin = op == "failed-pin";
    if (op == "cross") {
        require(argc == 6, "Expected command ID and required recording");
        print(submit<CrossStoreOutcome>(*owner, CrossStoreCommand{argv[4], input(argv[5])}));
    } else if (op == "portable-edit-race") {
        require(argc == 6, "Expected portable input and playlist");
        pausePortableStage = true;
        std::optional<CoreResult<PortableImportOutcome>> outcome;
        auto pending = take(owner->submit({}, ImportPortable{argv[4], {}},
            [&](auto result) { outcome = std::move(result); }));
        muzaiten::native::NativeTimer resume;
        resume.setInterval(2);
        resume.onTimeout([&] {
            if (!atPortableStage) return;
            resume.stop();
            try {
                const auto core = take(CoreStore::open(path.corePath()));
                const auto previous = take(core.playlist(argv[5]));
                require(previous && previous->itemCount == 2, "Staging exposed an incomplete playlist");
                submit<CoreCommandOutcome>(*owner, CoreCommand{"edit-during-portable-stage",
                    PlaylistCommand{UpdatePlaylist{argv[5], std::string("Independent edit"), {}, false}}, {}});
            } catch (...) {
                pending.cancel();
            }
            continuePortableStage.release();
        });
        resume.start();
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(7000);
        while (!outcome && std::chrono::steady_clock::now() < deadline) {
            loop.runOnce(10);
        }
        if (resume.isActive()) {
            pending.cancel();
            continuePortableStage.release();
        }
        require(outcome.has_value(), "Portable import did not complete around local edit");
        require(take(std::move(*outcome)).proposals == 1, "Portable edit race did not retain a proposal");
        const auto core = take(CoreStore::open(path.corePath()));
        const auto playlist = take(core.playlist(argv[5]));
        require(playlist && textMember(playlist->header, "name") == "Independent edit",
            "Portable import overwrote an independently committed edit");
        std::cout << "retained local edit and portable order proposal\n";
    } else if (op == "portable-import") {
        require(argc >= 5, "Expected portable input");
        ImportPortable command{argv[4], {}};
        for (int i = 5; i < argc; ++i) command.ancestors.emplace_back(argv[i]);
        const auto result = submit<PortableImportOutcome>(*owner, std::move(command));
        std::cout << "portable " << result.playlists << ' ' << result.proposals << ' ' << result.listens
            << ' ' << result.replayed << '\n';
    } else if (!pauseIntent.empty()) {
        require(argc == 5, "Expected required recording");
        cancelCross(*owner, op == "lost-interest" ? "lost" : std::string(pauseIntent), input(argv[4]));
    } else if (op == "trust" || op == "transient") {
        require(argc == 7, "Expected command ID, origin and decision");
        const auto decision = std::string_view(argv[6]) == "grant" ? UserTrust::Grant : UserTrust::Revoke;
        const auto result = submit<CoreCommandOutcome>(*owner, CoreCommand{argv[4], SetOriginTrust{argv[5], decision}, {}});
        std::cout << "core " << *result.acceptedFrontier << ' ' << result.replayed << '\n';
        if (op == "transient") {
            const auto caught = await<CoreResult<PairedCut>>([&](auto done) {
                take(owner->readPair({}, {}, std::move(done)));
            });
            require(!caught && caught.error().code == CoreErrorCode::Storage, "Transient drain claimed a complete cut");
        }
    } else if (op == "trust-twice") {
        require(argc == 5, "Expected origin");
        std::size_t acknowledged = 0;
        for (const auto decision : {UserTrust::Grant, UserTrust::Revoke})
            take(owner->submit({}, CoreCommand{decision == UserTrust::Grant ? "first" : "second",
                SetOriginTrust{argv[4], decision}, {}}, [&](auto result) {
                take(std::move(result));
                ++acknowledged;
            }));
        print(read(*owner));
        require(acknowledged == 2, "Trust commands did not acknowledge");
    } else if (op == "read") {
        print(read(*owner, [&](const PairedRead &pair, const auto &) -> CoreResult<void> {
            if (argc == 6) std::cout << "held " << take(pair.core.find(argv[4])).has_value()
                << ' ' << take(pair.history.find(argv[5])).has_value() << '\n';
            return {};
        }));
    } else if (op == "count-views") {
        const auto start = steps.load(), startScans = scans.load();
        const auto hits = pageHits.load(), misses = pageMisses.load();
        (void) read(*owner, [&](const PairedRead &pair, const auto &stop) -> CoreResult<void> {
            try {
                countViews(pair, stop);
                return {};
            } catch (const CoreError &error) {
                return std::unexpected(error);
            }
        });
        if (countCost)
            std::cerr << "read-vm-fullscan " << steps - start << ' ' << scans - startScans
                << " sqlite-cache-hit-miss " << pageHits - hits << ' ' << pageMisses - misses << '\n';
    } else if (op == "sources") {
        require(argc == 5, "Expected recording ID");
        const auto group = owner->sourceIndex()->find(argv[4]);
        print(read(*owner, [&](const PairedRead &pair, const auto &) -> CoreResult<void> {
            const auto expected = take(pair.core.recordingSources(argv[4]));
            std::vector<RecordingSource> actual;
            if (group)
                for (const auto &source : group->sources) actual.push_back(source.accepted);
            require(actual == expected, "Reopened source index differs from the paired Core cut");
            for (const auto &source : actual) std::cout << "source " << source.id << '\n';
            return {};
        }));
    } else if (op == "effect") {
        require(argc == 5, "Expected sequence");
        auto start = steps.load();
        auto startScans = scans.load();
        print(read(*owner, [&](const PairedRead &pair, const auto &) -> CoreResult<void> {
            const auto event = take(pair.operation(std::stoull(argv[4])));
            if (event) std::cout << "event " << static_cast<int>(event->disposition) << ' '
                << event->commandId.value_or("-") << '\n';
            for (const auto &id : take(pair.affectedListens(std::stoull(argv[4]))))
                std::cout << "dirty " << id << '\n';
            return {};
        }));
        std::cout << "read-cost " << steps - start << ' ' << scans - startScans << '\n';
    } else if (op == "race") {
        require(argc == 8, "Expected two recording and listen IDs");
        race(*owner, argv[4], argv[5], argv[6], argv[7]);
    } else if (op == "count-overlap") {
        require(argc == 7, "Expected command, recording and listener IDs");
        countOverlap(*owner, argv[4], argv[5], argv[6], input(argv[5]));
    } else if (op == "cancel-derived") {
        require(argc == 6 || (argc == 7 && std::string_view(argv[6]) == "excluded"),
            "Expected new listen and recording IDs and optional exclusion");
        cancelDerived(*owner, argv[4], argv[5], argc == 7);
    } else if (op == "close-scanning") {
        closeWhileScanning(*owner);
    } else if (op == "lagging-read" || op == "lagging-close" || op == "unwitnessed-core"
        || op == "retry-core-witness") {
        require(argc == 6, "Expected listen and recording IDs");
        blockedWitness(*owner, path, argv[1], argv[2], op, argv[4], argv[5]);
    } else if (op == "retry-witness") {
        require(argc == 6, "Expected listen and recording IDs");
        retryWitness(*owner, path, argv[1], argv[2], argv[4], argv[5]);
    } else if (op == "failed-first-pin" || op == "failed-pin" || op == "cancel-pin"
        || op == "drop-pin" || op == "close-pin") {
        auto interest = std::make_unique<muzaiten::native::AliveGuard>();
        bool scanRan = false;
        if (op == "drop-pin" || op == "close-pin") {
            auto attempt = take(owner->readPair(interest->token(), [&](const auto &, const auto &) -> CoreResult<void> {
                scanRan = true;
                return {};
            }, [](auto) {}));
            std::ignore = attempt;
            if (op == "drop-pin") interest.reset();
            else owner->close();
        } else {
            const auto failed = await<CoreResult<PairedCut>>([&](auto done) {
                auto request = take(owner->readPair({}, {}, std::move(done)));
                if (op == "cancel-pin") request.cancel();
            });
            require(!failed, "Failed or cancelled pin returned a cut");
        }
        if (op != "close-pin") {
            const auto later = submit<CoreCommandOutcome>(*owner, CoreCommand{"after-pin", AdmitCatalogue{}, {}});
            require(later.acceptedFrontier.has_value(), "Failed pin stranded ordinary writes");
        }
        require(!scanRan, "Cancelled requester still scanned");
    } else {
        require(op == "init", "Unknown operation");
    }
    owner.reset();
    std::cout << "cost " << steps << ' ' << scans << '\n';
    return 0;
}

}

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    int result = 1;
    try {
        result = run(argc, argv);
    } catch (const CoreError &error) {
        std::cerr << error.detail << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
    }
    if (openConnections.load() != 0) {
        std::cerr << "Process finished while store connections were still open\n";
        return 2;
    }
    return result;
}
