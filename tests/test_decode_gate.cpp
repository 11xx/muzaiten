#include "NativeTest.h"
#include "fs/MediaProbe.h"
#include "indexer/DecodeGate.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

class TestDecodeGate final {
public:
    NT_SUITE(TestDecodeGate)
        NT_CASE(clampsInitialTarget)
        NT_CASE(shrinksOnSlowWindow)
        NT_CASE(growsOnFastWindow)
        NT_CASE(holdsInsideDeadBand)
        NT_CASE(ignoresNonDecodes)
        NT_CASE(mediaProbeNames)
        NT_CASE(admitsOverBudgetReservationExclusively)
        NT_CASE(reservedNeverExceedsBudgetOrOneTrack)
        NT_CASE(permitsReleaseOnErrorAndStop)
        NT_CASE(growthYieldsToTheOldestHolder)
        NT_CASE(zeroBudgetAdmitsEverything)
    NT_END_SUITE()

    void clampsInitialTarget();
    void shrinksOnSlowWindow();
    void growsOnFastWindow();
    void holdsInsideDeadBand();
    void ignoresNonDecodes();
    void mediaProbeNames();
    void admitsOverBudgetReservationExclusively();
    void reservedNeverExceedsBudgetOrOneTrack();
    void permitsReleaseOnErrorAndStop();
    void growthYieldsToTheOldestHolder();
    void zeroBudgetAdmitsEverything();
};

namespace {

void feedWindow(DecodeGate &gate, double ms, bool &changed)
{
    changed = false;
    for (int i = 0; i < 8; ++i) {
        changed = gate.recordDecodeMs(ms) || changed;
    }
}

bool neverStop()
{
    return false;
}

// True once `flag` is set, polling for up to two seconds.
bool becomes(const std::atomic_bool &flag)
{
    for (int attempt = 0; attempt < 200 && !flag.load(); ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return flag.load();
}

// True when `flag` is still unset after a pause long enough for a waiter
// that was wrongly admitted to have run.
bool staysUnset(const std::atomic_bool &flag)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    return !flag.load();
}

} // namespace

void TestDecodeGate::clampsInitialTarget()
{
    NT_COMPARE(DecodeGate(2, 1, 16).target(), 2);
    NT_COMPARE(DecodeGate(99, 1, 16).target(), 16);
    NT_COMPARE(DecodeGate(0, 1, 16).target(), 1);
    NT_COMPARE(DecodeGate(4, 1, 16).initialTarget(), 4);
}

void TestDecodeGate::shrinksOnSlowWindow()
{
    DecodeGate gate(4, 1, 16);
    bool changed = false;
    feedWindow(gate, 15000.0, changed);
    NT_VERIFY(changed);
    NT_COMPARE(gate.target(), 3);
    feedWindow(gate, 15000.0, changed);
    feedWindow(gate, 15000.0, changed);
    feedWindow(gate, 15000.0, changed);
    NT_COMPARE(gate.target(), 1);
    feedWindow(gate, 15000.0, changed);
    NT_VERIFY(!changed);
    NT_COMPARE(gate.target(), 1); // floor holds
}

void TestDecodeGate::growsOnFastWindow()
{
    DecodeGate gate(2, 1, 4);
    bool changed = false;
    feedWindow(gate, 500.0, changed);
    NT_VERIFY(changed);
    NT_COMPARE(gate.target(), 3);
    feedWindow(gate, 500.0, changed);
    NT_COMPARE(gate.target(), 4);
    feedWindow(gate, 500.0, changed);
    NT_VERIFY(!changed);
    NT_COMPARE(gate.target(), 4); // cap holds
}

void TestDecodeGate::holdsInsideDeadBand()
{
    // Contended-but-progressing latency on the reference network mount:
    // exactly the case the brake must NOT touch, because that width still
    // wins on aggregate throughput.
    DecodeGate gate(3, 1, 16);
    bool changed = false;
    feedWindow(gate, 4200.0, changed);
    NT_VERIFY(!changed);
    NT_COMPARE(gate.target(), 3);
}

void TestDecodeGate::ignoresNonDecodes()
{
    DecodeGate gate(3, 1, 16);
    for (int i = 0; i < 64; ++i) {
        NT_VERIFY(!gate.recordDecodeMs(0.0));
    }
    NT_COMPARE(gate.target(), 3);
}

void TestDecodeGate::mediaProbeNames()
{
    NT_COMPARE(MediaProbe::name(MediaProbe::Class::Fast), std::string("fast"));
    NT_COMPARE(MediaProbe::name(MediaProbe::Class::Rotational), std::string("rotational"));
    NT_COMPARE(MediaProbe::name(MediaProbe::Class::Network), std::string("network"));
    NT_VERIFY(!MediaProbe::seekSensitive(MediaProbe::Class::Fast));
    NT_VERIFY(MediaProbe::seekSensitive(MediaProbe::Class::Rotational));
    NT_VERIFY(MediaProbe::seekSensitive(MediaProbe::Class::Network));
    // classify() must never crash on ordinary paths; the concrete class
    // depends on the host running the tests.
    const MediaProbe::Class root = MediaProbe::classify("/");
    NT_VERIFY(root == MediaProbe::Class::Fast || root == MediaProbe::Class::Rotational
        || root == MediaProbe::Class::Network);
}

// Claim: a reservation larger than the whole budget waits until nothing else
// is reserved, then runs alone, and later arrivals wait behind it. Rejects
// both refusing it and admitting it beside other work.
void TestDecodeGate::admitsOverBudgetReservationExclusively()
{
    DecodeGate gate(4, 1, 4, 100);
    std::optional<DecodeGate::Permit> small = gate.admit(40, neverStop);
    NT_VERIFY(small.has_value());

    std::atomic_bool largeAdmitted = false;
    std::atomic_bool releaseLarge = false;
    std::thread large([&]() {
        std::optional<DecodeGate::Permit> permit = gate.admit(150, neverStop);
        largeAdmitted = true;
        while (!releaseLarge.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    NT_VERIFY(staysUnset(largeAdmitted));

    std::atomic_bool laterAdmitted = false;
    std::thread later([&]() {
        std::optional<DecodeGate::Permit> permit = gate.admit(10, neverStop);
        laterAdmitted = true;
    });
    // 40 + 10 fits the budget, but arrival order puts it behind the large one.
    NT_VERIFY(staysUnset(laterAdmitted));

    small.reset();
    NT_VERIFY(becomes(largeAdmitted));
    NT_COMPARE(gate.reservedBytes(), std::int64_t{150});
    NT_VERIFY(staysUnset(laterAdmitted));

    releaseLarge = true;
    large.join();
    NT_VERIFY(becomes(laterAdmitted));
    later.join();
    NT_COMPARE(gate.reservedBytes(), std::int64_t{0});
    NT_COMPARE(gate.admissionStats().exclusiveAdmissions, 1);
}

// Claim: with tracks that outgrow their estimates, run concurrently, the
// reserved total never passes the larger of the budget and the largest single
// reservation. Rejects granting growth beyond the budget while others hold.
void TestDecodeGate::reservedNeverExceedsBudgetOrOneTrack()
{
    constexpr std::int64_t kBudget = 1000;
    DecodeGate gate(8, 1, 8, kBudget);
    std::atomic<std::int64_t> largest = 0;
    std::atomic_int completed = 0;
    std::vector<std::thread> workers;
    for (int worker = 0; worker < 8; ++worker) {
        workers.emplace_back([&, worker]() {
            std::mt19937 random(static_cast<unsigned>(worker + 1));
            std::uniform_int_distribution<std::int64_t> sizes(50, 700);
            for (int track = 0; track < 40; ++track) {
                // One track in ten is larger than the whole budget.
                const std::int64_t actual = track % 10 == 3 ? 1400 : sizes(random);
                // Exercise exclusive admission even if the workers run serially.
                const bool knownLarge = track == 3;
                std::int64_t estimate = knownLarge ? actual : actual / 3;
                while (true) {
                    std::optional<DecodeGate::Permit> permit = gate.admit(estimate, neverStop);
                    bool yielded = false;
                    for (std::int64_t size = estimate; size < actual && !yielded;) {
                        size = std::min(actual, size + 60);
                        const DecodeGate::Growth growth = permit->resize(size, neverStop);
                        yielded = growth == DecodeGate::Growth::Yield;
                        if (yielded) {
                            estimate = size;
                        }
                    }
                    if (!yielded) {
                        std::int64_t seen = largest.load();
                        while (actual > seen && !largest.compare_exchange_weak(seen, actual)) {
                        }
                        std::this_thread::sleep_for(std::chrono::microseconds(200));
                        break;
                    }
                }
                ++completed;
            }
        });
    }
    for (std::thread &worker : workers) {
        worker.join();
    }
    NT_COMPARE(completed.load(), 320);
    NT_COMPARE(gate.reservedBytes(), std::int64_t{0});
    const DecodeGate::AdmissionStats stats = gate.admissionStats();
    NT_VERIFY2(stats.peakReservedBytes <= std::max(kBudget, largest.load()),
        "peak " + std::to_string(stats.peakReservedBytes)
            + ", budget " + std::to_string(kBudget)
            + ", largest track " + std::to_string(largest.load()));
    NT_VERIFY(stats.exclusiveAdmissions >= 8);
}

// Claim: a permit returns its bytes when an error unwinds its scope, and a
// stop wakes waiting admissions and growths without granting or leaking
// anything. Rejects reservations that outlive a failed or canceled track.
void TestDecodeGate::permitsReleaseOnErrorAndStop()
{
    DecodeGate gate(2, 1, 2, 100);
    try {
        std::optional<DecodeGate::Permit> permit = gate.admit(60, neverStop);
        NT_COMPARE(gate.reservedBytes(), std::int64_t{60});
        throw std::runtime_error("decode failed");
    } catch (const std::runtime_error &) {
    }
    NT_COMPARE(gate.reservedBytes(), std::int64_t{0});

    std::atomic_bool stop = false;
    const DecodeGate::StopPredicate stopRequested = [&]() { return stop.load(); };
    std::optional<DecodeGate::Permit> first = gate.admit(50, neverStop);
    std::optional<DecodeGate::Permit> second = gate.admit(50, neverStop);

    // A queued admission and a growth that does not fit both wait...
    std::atomic_bool admitReturned = false;
    std::atomic_bool admitGranted = true;
    std::thread admitter([&]() {
        admitGranted = gate.admit(10, stopRequested).has_value();
        admitReturned = true;
    });
    std::atomic_bool growthReturned = false;
    std::atomic<DecodeGate::Growth> growth = DecodeGate::Growth::Granted;
    std::thread grower([&]() {
        growth = second->resize(90, stopRequested);
        growthReturned = true;
    });
    NT_VERIFY(staysUnset(admitReturned));
    NT_VERIFY(staysUnset(growthReturned));

    // ...until the stop, which grants neither.
    stop = true;
    NT_VERIFY(becomes(admitReturned));
    NT_VERIFY(becomes(growthReturned));
    admitter.join();
    grower.join();
    NT_VERIFY(!admitGranted.load());
    NT_COMPARE(growth.load(), DecodeGate::Growth::Stopped);
    NT_COMPARE(gate.reservedBytes(), std::int64_t{100});

    first.reset();
    second.reset();
    NT_COMPARE(gate.reservedBytes(), std::int64_t{0});
}

// Claim: when every holder waits to grow, the younger ones yield so the
// oldest can finish alone; nobody deadlocks. Rejects waiting forever.
void TestDecodeGate::growthYieldsToTheOldestHolder()
{
    DecodeGate gate(2, 1, 2, 100);
    std::optional<DecodeGate::Permit> oldest = gate.admit(50, neverStop);
    std::optional<DecodeGate::Permit> younger = gate.admit(50, neverStop);

    std::atomic_bool oldestGrew = false;
    std::atomic<DecodeGate::Growth> oldestGrowth = DecodeGate::Growth::Stopped;
    std::thread growOldest([&]() {
        oldestGrowth = oldest->resize(80, neverStop);
        oldestGrew = true;
    });
    NT_VERIFY(staysUnset(oldestGrew));

    NT_COMPARE(younger->resize(80, neverStop), DecodeGate::Growth::Yield);
    NT_VERIFY(staysUnset(oldestGrew));
    younger.reset();
    NT_VERIFY(becomes(oldestGrew));
    growOldest.join();
    NT_COMPARE(oldestGrowth.load(), DecodeGate::Growth::Granted);
    NT_COMPARE(gate.reservedBytes(), std::int64_t{80});
    NT_COMPARE(gate.admissionStats().yields, 1);
}

void TestDecodeGate::zeroBudgetAdmitsEverything()
{
    DecodeGate gate(2, 1, 2);
    std::optional<DecodeGate::Permit> first = gate.admit(1'000'000, neverStop);
    std::optional<DecodeGate::Permit> second = gate.admit(1'000'000, neverStop);
    NT_COMPARE(second->resize(5'000'000, neverStop), DecodeGate::Growth::Granted);
    NT_COMPARE(gate.reservedBytes(), std::int64_t{6'000'000});
    NT_COMPARE(gate.admissionStats().exclusiveAdmissions, 0);
}

NT_MAIN(TestDecodeGate)
