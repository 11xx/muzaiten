#include "fs/MediaProbe.h"
#include "indexer/DecodeGate.h"

#include <QtTest>

#include <atomic>
#include <chrono>
#include <optional>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

class TestDecodeGate : public QObject
{
    Q_OBJECT

private slots:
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
    QCOMPARE(DecodeGate(2, 1, 16).target(), 2);
    QCOMPARE(DecodeGate(99, 1, 16).target(), 16);
    QCOMPARE(DecodeGate(0, 1, 16).target(), 1);
    QCOMPARE(DecodeGate(4, 1, 16).initialTarget(), 4);
}

void TestDecodeGate::shrinksOnSlowWindow()
{
    DecodeGate gate(4, 1, 16);
    bool changed = false;
    feedWindow(gate, 15000.0, changed);
    QVERIFY(changed);
    QCOMPARE(gate.target(), 3);
    feedWindow(gate, 15000.0, changed);
    feedWindow(gate, 15000.0, changed);
    feedWindow(gate, 15000.0, changed);
    QCOMPARE(gate.target(), 1);
    feedWindow(gate, 15000.0, changed);
    QVERIFY(!changed);
    QCOMPARE(gate.target(), 1); // floor holds
}

void TestDecodeGate::growsOnFastWindow()
{
    DecodeGate gate(2, 1, 4);
    bool changed = false;
    feedWindow(gate, 500.0, changed);
    QVERIFY(changed);
    QCOMPARE(gate.target(), 3);
    feedWindow(gate, 500.0, changed);
    QCOMPARE(gate.target(), 4);
    feedWindow(gate, 500.0, changed);
    QVERIFY(!changed);
    QCOMPARE(gate.target(), 4); // cap holds
}

void TestDecodeGate::holdsInsideDeadBand()
{
    // Contended-but-progressing latency on the reference network mount:
    // exactly the case the brake must NOT touch, because that width still
    // wins on aggregate throughput.
    DecodeGate gate(3, 1, 16);
    bool changed = false;
    feedWindow(gate, 4200.0, changed);
    QVERIFY(!changed);
    QCOMPARE(gate.target(), 3);
}

void TestDecodeGate::ignoresNonDecodes()
{
    DecodeGate gate(3, 1, 16);
    for (int i = 0; i < 64; ++i) {
        QVERIFY(!gate.recordDecodeMs(0.0));
    }
    QCOMPARE(gate.target(), 3);
}

void TestDecodeGate::mediaProbeNames()
{
    QCOMPARE(QString::fromStdString(MediaProbe::name(MediaProbe::Class::Fast)), QStringLiteral("fast"));
    QCOMPARE(QString::fromStdString(MediaProbe::name(MediaProbe::Class::Rotational)), QStringLiteral("rotational"));
    QCOMPARE(QString::fromStdString(MediaProbe::name(MediaProbe::Class::Network)), QStringLiteral("network"));
    QVERIFY(!MediaProbe::seekSensitive(MediaProbe::Class::Fast));
    QVERIFY(MediaProbe::seekSensitive(MediaProbe::Class::Rotational));
    QVERIFY(MediaProbe::seekSensitive(MediaProbe::Class::Network));
    // classify() must never crash on ordinary paths; the concrete class
    // depends on the host running the tests.
    const MediaProbe::Class root = MediaProbe::classify("/");
    QVERIFY(root == MediaProbe::Class::Fast || root == MediaProbe::Class::Rotational
            || root == MediaProbe::Class::Network);
}

// Claim: a reservation larger than the whole budget waits until nothing else
// is reserved, then runs alone, and later arrivals wait behind it. Rejects
// both refusing it and admitting it beside other work.
void TestDecodeGate::admitsOverBudgetReservationExclusively()
{
    DecodeGate gate(4, 1, 4, 100);
    std::optional<DecodeGate::Permit> small = gate.admit(40, neverStop);
    QVERIFY(small);

    std::atomic_bool largeAdmitted = false;
    std::atomic_bool releaseLarge = false;
    std::thread large([&]() {
        std::optional<DecodeGate::Permit> permit = gate.admit(150, neverStop);
        largeAdmitted = true;
        while (!releaseLarge.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    QVERIFY(staysUnset(largeAdmitted));

    std::atomic_bool laterAdmitted = false;
    std::thread later([&]() {
        std::optional<DecodeGate::Permit> permit = gate.admit(10, neverStop);
        laterAdmitted = true;
    });
    // 40 + 10 fits the budget, but arrival order puts it behind the large one.
    QVERIFY(staysUnset(laterAdmitted));

    small.reset();
    QVERIFY(becomes(largeAdmitted));
    QCOMPARE(gate.reservedBytes(), 150);
    QVERIFY(staysUnset(laterAdmitted));

    releaseLarge = true;
    large.join();
    QVERIFY(becomes(laterAdmitted));
    later.join();
    QCOMPARE(gate.reservedBytes(), 0);
    QCOMPARE(gate.admissionStats().exclusiveAdmissions, 1);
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
                std::int64_t estimate = actual / 3;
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
    QCOMPARE(completed.load(), 320);
    QCOMPARE(gate.reservedBytes(), 0);
    const DecodeGate::AdmissionStats stats = gate.admissionStats();
    QVERIFY2(stats.peakReservedBytes <= std::max(kBudget, largest.load()),
             qPrintable(QStringLiteral("peak %1, budget %2, largest track %3")
                            .arg(stats.peakReservedBytes)
                            .arg(kBudget)
                            .arg(largest.load())));
    QVERIFY(stats.exclusiveAdmissions > 0 || stats.yields > 0);
}

// Claim: a permit returns its bytes when an error unwinds its scope, and a
// stop wakes waiting admissions and growths without granting or leaking
// anything. Rejects reservations that outlive a failed or canceled track.
void TestDecodeGate::permitsReleaseOnErrorAndStop()
{
    DecodeGate gate(2, 1, 2, 100);
    try {
        std::optional<DecodeGate::Permit> permit = gate.admit(60, neverStop);
        QCOMPARE(gate.reservedBytes(), 60);
        throw std::runtime_error("decode failed");
    } catch (const std::runtime_error &) {
    }
    QCOMPARE(gate.reservedBytes(), 0);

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
    QVERIFY(staysUnset(admitReturned));
    QVERIFY(staysUnset(growthReturned));

    // ...until the stop, which grants neither.
    stop = true;
    QVERIFY(becomes(admitReturned));
    QVERIFY(becomes(growthReturned));
    admitter.join();
    grower.join();
    QVERIFY(!admitGranted.load());
    QCOMPARE(growth.load(), DecodeGate::Growth::Stopped);
    QCOMPARE(gate.reservedBytes(), 100);

    first.reset();
    second.reset();
    QCOMPARE(gate.reservedBytes(), 0);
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
    QVERIFY(staysUnset(oldestGrew));

    QCOMPARE(younger->resize(80, neverStop), DecodeGate::Growth::Yield);
    QVERIFY(staysUnset(oldestGrew));
    younger.reset();
    QVERIFY(becomes(oldestGrew));
    growOldest.join();
    QCOMPARE(oldestGrowth.load(), DecodeGate::Growth::Granted);
    QCOMPARE(gate.reservedBytes(), 80);
    QCOMPARE(gate.admissionStats().yields, 1);
}

void TestDecodeGate::zeroBudgetAdmitsEverything()
{
    DecodeGate gate(2, 1, 2);
    std::optional<DecodeGate::Permit> first = gate.admit(1'000'000, neverStop);
    std::optional<DecodeGate::Permit> second = gate.admit(1'000'000, neverStop);
    QCOMPARE(second->resize(5'000'000, neverStop), DecodeGate::Growth::Granted);
    QCOMPARE(gate.reservedBytes(), 6'000'000);
    QCOMPARE(gate.admissionStats().exclusiveAdmissions, 0);
}

QTEST_MAIN(TestDecodeGate)
#include "test_decode_gate.moc"
