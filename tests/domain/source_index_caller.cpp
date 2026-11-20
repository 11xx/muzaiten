#include "ProcessCoordinator.h"
#include "RuntimeFixture.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QApplication>
#include <QEventLoop>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTimer>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <semaphore>
#include <stdexcept>

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace d = muzaiten::domain;
namespace m = muzaiten::musicdata;
namespace rt = muzaiten::runtime;
using namespace std::chrono_literals;
using namespace Qt::StringLiterals;
using Clock = std::chrono::steady_clock;

namespace {

void require(bool ok, std::string_view message)
{
    if (!ok) throw std::runtime_error(std::string(message));
}

template<class T>
T take(d::CoreResult<T> result)
{
    if (!result) throw std::runtime_error(result.error().detail);
    if constexpr (!std::is_void_v<T>) return std::move(*result);
}

template<class T>
T await(auto start)
{
    QEventLoop loop;
    auto reply = std::make_shared<std::optional<T>>();
    start([reply, finished = QPointer(&loop)](T value) {
        reply->emplace(std::move(value));
        if (finished) finished->quit();
    });
    QTimer::singleShot(20000, &loop, &QEventLoop::quit);
    if (!*reply) loop.exec();
    require(reply->has_value(), "Timed out waiting for a production caller reply");
    return std::move(**reply);
}

template<class Outcome>
d::CoreResult<Outcome> submit(d::DomainCoordinator &owner, auto command)
{
    return await<d::CoreResult<Outcome>>([&](auto reply) {
        take(owner.submit(nullptr, std::move(command), std::move(reply)));
    });
}

std::string id(std::string_view kind) { return m::TypeId::mint(kind).format(); }

using Members = std::initializer_list<std::pair<std::string_view, m::Value>>;
m::Value object(Members fields)
{
    m::Value body{m::Value::Map{}};
    for (const auto &[key, value] : fields)
        m::setMember(body, key, m::decodeRecord(m::encodeRecord(value)));
    return body;
}

m::Value text(std::string_view value) { return m::stringValue(value); }
m::Value number(std::uint64_t value) { return {value}; }

d::CatalogueItem record(m::RecordKind kind, const std::string &identity, Members fields = {})
{
    auto body = object(fields);
    m::setMember(body, "id", text(identity));
    return {kind, m::encodeRecord(body)};
}

d::CatalogueItem link(const std::string &identity, const std::string &origin, const std::string &from,
    std::string_view relation, const std::string &to, std::string_view state = "accepted",
    std::string_view supersedes = {})
{
    m::Value::Array parents;
    if (!supersedes.empty()) parents.push_back(text(supersedes));
    std::string_view left = from, right = to;
    if (relation == "same-as" && left > right) std::swap(left, right);
    return record(m::RecordKind::Link, identity, {{"origin", text(origin)}, {"from", text(left)},
        {"relation", text(relation)}, {"to", text(right)}, {"state", text(state)}, {"at", number(1)},
        {"supersedes", {std::move(parents)}}});
}

d::CatalogueItem file(const std::string &identity)
{
    return record(m::RecordKind::File, identity, {{"locator", text("/synthetic/music/" + identity)}});
}

d::CatalogueItem listing(const std::string &identity, std::string_view service,
    std::string_view instance = {})
{
    if (!instance.empty())
        return record(m::RecordKind::Listing, identity, {{"service", text(service)}, {"key", text(identity)},
            {"scope", text("account")}, {"instance", text(instance)}});
    return record(m::RecordKind::Listing, identity, {{"service", text(service)}, {"key", text(identity)},
        {"scope", text("public")}});
}

d::CatalogueItem release(const std::string &identity, const std::string &track)
{
    auto tracks = object({{"id", text(track)}, {"position", number(1)}, {"title", text("Same Title")}});
    m::Value::Array trackRows;
    trackRows.push_back(std::move(tracks));
    auto medium = object({{"position", number(1)}, {"tracks", {std::move(trackRows)}}});
    m::Value::Array media;
    media.push_back(std::move(medium));
    return record(m::RecordKind::Release, identity, {{"title", text("Same Title")}, {"media", {std::move(media)}}});
}

d::AdmitCatalogue batch(std::vector<d::CatalogueItem> records)
{
    d::AdmitCatalogue value;
    value.carrier = m::Carrier::Mhm;
    value.records = std::move(records);
    return value;
}

d::CoreCommandOutcome write(d::DomainCoordinator &owner, std::string name, std::vector<d::CatalogueItem> records)
{
    return take(submit<d::CoreCommandOutcome>(owner, d::CoreCommand{
        std::move(name), batch(std::move(records)), {}}));
}

std::atomic_bool denyCoreCommit{false}, holdHistoryReceipt{false}, atHistoryReceipt{false};
std::atomic_uint64_t projections{0}, graphSeeds{0}, sourceLoads{0}, sourceWrites{0}, runtimeSql{0};
std::binary_semaphore resumeReceipt{0};
thread_local bool measuringRuntime = false, projectedForFault = false;

int instrument(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    const auto *filename = sqlite3_db_filename(db, "main");
    const std::string_view name(filename ? filename : "");
    if (name.ends_with("/core.sqlite") && sqlite3_db_readonly(db, "main") == 0) {
        const auto status = sqlite3_set_authorizer(db,
            [](void *, int action, const char *operation, const char *, const char *, const char *) {
                if (action == SQLITE_TRANSACTION && std::string_view(operation) == "BEGIN")
                    projectedForFault = false;
                if (action == SQLITE_TRANSACTION && std::string_view(operation) == "COMMIT"
                    && projectedForFault && denyCoreCommit.exchange(false)) return SQLITE_DENY;
                return SQLITE_OK;
            }, nullptr);
        if (status != SQLITE_OK) return status;
    }
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, [](unsigned, void *, void *statement, void *) {
        if (measuringRuntime) ++runtimeSql;
        const auto *statementSql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        const std::string_view sql(statementSql ? statementSql : "");
        if (sql.starts_with("SELECT k,from_rid,to_rid,to_term,state")
            && sql.find("WHERE to_rid") != std::string_view::npos) {
            ++projections;
        }
        if (sql.starts_with("SELECT DISTINCT to_term FROM link_key")) ++graphSeeds;
        if (sql == "SELECT canonical,body FROM ops_source_group") ++sourceLoads;
        if (sql.starts_with("INSERT INTO ops_source_group") || sql.starts_with("DELETE FROM ops_source_group")) {
            ++sourceWrites;
            if (denyCoreCommit) projectedForFault = true;
        }
        if (sql.starts_with("INSERT INTO ops_pair_receipt") && holdHistoryReceipt.exchange(false)) {
            atHistoryReceipt = true;
            resumeReceipt.acquire();
        }
        return 0;
    }, nullptr);
}

muzaiten::test::ProcessCoordinator open(const d::HistoryPath &path, d::DomainOpen mode)
{
    muzaiten::test::ProcessCoordinator owner;
    take(await<d::CoreResult<void>>([&](auto reply) {
        owner = muzaiten::test::makeProcessCoordinator(path, mode, std::move(reply));
        require(!owner->sourceIndex(), "Owner exposed a source snapshot before readiness");
    }));
    require(owner->sourceIndex() != nullptr, "Owner was ready without a source snapshot");
    return owner;
}

void compare(d::DomainCoordinator &owner, const std::string &recording)
{
    const auto snapshot = owner.sourceIndex();
    take(await<d::CoreResult<d::PairedCut>>([&](auto reply) {
        take(owner.readPair(nullptr, [snapshot, recording](const auto &stores, const auto &) -> d::CoreResult<void> {
            const auto expected = stores.core.recordingSources(recording);
            if (!expected) return std::unexpected(expected.error());
            std::vector<d::RecordingSource> actual;
            const auto entry = snapshot->find(recording);
            if (entry)
                for (const auto &source : entry->sources) actual.push_back(source.accepted);
            const auto refused = [](std::string reason) -> d::CoreResult<void> {
                return std::unexpected(d::CoreError{d::CoreErrorCode::Rejected,
                    std::move(reason)});
            };
            if (actual != *expected) return refused("Published sources or witnesses differ from the typed Core view");
            if (!entry) return {};
            const auto alias = stores.core.canonical(d::AliasRelation::SameAs, recording);
            if (!alias) return std::unexpected(alias.error());
            if (entry->members != alias->members || entry->canonical != alias->canonical)
                return refused("Published source membership differs from the typed Core view");
            for (const auto &source : entry->sources) {
                const auto held = stores.core.find(source.accepted.id);
                if (!held) return std::unexpected(held.error());
                if (!*held) return refused("Published source has no holding");
                const auto body = m::decodeRecord((*held)->body);
                if (const auto *local = std::get_if<d::LocalSourceAddress>(&source.address)) {
                    if (local->locator != m::textMember(body, "locator"))
                        return refused("Published locator differs from its holding");
                } else {
                    const auto &listing = std::get<d::ListingSourceAddress>(source.address);
                    const auto *instance = m::get<std::string>(m::member(body, "instance"));
                    if (listing.service != m::textMember(body, "service") || listing.key != m::textMember(body, "key")
                        || listing.accountScoped != (m::textMember(body, "scope") == "account")
                        || listing.instance != (instance ? std::optional(*instance) : std::nullopt))
                        return refused("Published listing address differs from its holding");
                }
            }
            return {};
        }, std::move(reply)));
    }));
}

void verifyReopen(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    std::initializer_list<std::string> recordings)
{
    const auto old = owner->sourceIndex();
    owner.reset();
    projections = graphSeeds = sourceLoads = sourceWrites = 0;
    owner = open(path, d::DomainOpen::ExistingPair);
    require(projections == 0 && graphSeeds == 0 && sourceLoads == 1 && sourceWrites == 0,
        "Ordinary coordinator reopen rebuilt the source graph");
    for (const auto &recording : recordings) {
        const auto before = old->find(recording);
        const auto after = owner->sourceIndex()->find(recording);
        require(bool(before) == bool(after) && (!before || *before == *after),
            "Restart changed committed source membership, addresses or witnesses");
        compare(*owner, recording);
    }
}

bool contains(const d::SourceIndex &index, const std::string &recording, const std::string &source)
{
    const auto found = index.find(recording);
    return found && std::ranges::any_of(found->sources, [&](const auto &row) { return row.accepted.id == source; });
}

std::size_t allocated()
{
#ifdef __GLIBC__
    const auto heap = mallinfo2();
    return heap.uordblks + heap.hblkhd;
#else
    return 0;
#endif
}

std::size_t resident()
{
    std::ifstream rollup("/proc/self/smaps_rollup");
    for (std::string line; std::getline(rollup, line);)
        if (line.starts_with("Rss:")) return std::stoul(line.substr(4)) * 1024;
    return 0;
}

double ms(Clock::duration elapsed)
{
    return std::chrono::duration<double, std::milli>(elapsed).count();
}

struct Example {
    std::string recording = id("recording"), alias = id("recording"), noMatch = id("recording");
    std::string edition = id("release"), otherEdition = id("release");
    std::string track = id("track"), otherTrack = id("track");
    std::string local = id("file"), otherLocal = id("file");
    std::string original = id("listing"), privateListing = id("listing"), otherService = id("listing");
    std::string unproved = id("listing"), candidate = id("listing"), denied = id("listing");
    std::string conflict = id("listing");
    std::string originalLink = id("link");
    std::string privateLink = id("link"), sameAs = id("link");

    std::vector<d::CatalogueItem> records(const std::string &origin) const
    {
        using enum m::RecordKind;
        return {record(Recording, recording, {{"title", text("Same Title")}}), record(Recording, alias),
            record(Recording, noMatch), release(edition, track), release(otherEdition, otherTrack),
            file(local), file(otherLocal), listing(original, "alpha"), listing(privateListing, "alpha", "account-one"),
            listing(otherService, "beta"), listing(unproved, "alpha", "account-one"), listing(candidate, "beta"),
            listing(denied, "beta"), listing(conflict, "beta"),
            link(id("link"), origin, track, "plays-recording", recording),
            link(id("link"), origin, otherTrack, "plays-recording", recording),
            link(id("link"), origin, local, "file-of", track),
            link(id("link"), origin, otherLocal, "file-of", otherTrack),
            link(originalLink, origin, original, "listing-of", track),
            link(privateLink, origin, privateListing, "listing-of", alias),
            link(id("link"), origin, otherService, "listing-of", recording),
            link(id("link"), origin, candidate, "listing-of", recording, "candidate"),
            link(id("link"), origin, denied, "listing-of", recording, "rejected"),
            link(id("link"), origin, conflict, "listing-of", recording),
            link(id("link"), origin, conflict, "listing-of", recording, "rejected"),
            link(sameAs, origin, alias, "same-as", recording)};
    }
};

rt::ListingRoute route(std::string connection, std::string service,
    std::optional<std::string> accountInstance = {})
{
    return {std::move(connection), std::move(service), accountInstance.has_value(), std::move(accountInstance)};
}

void allow(rt::SourceAvailability &available, const std::string &listingId, rt::ListingRoute eligible)
{
    auto &entry = available.listings[listingId];
    entry.bound.emplace(eligible.connection, eligible);
    entry.preferred = std::move(eligible);
}

void populate(d::DomainCoordinator &owner, const std::string &origin, const std::string &wideRecording,
    unsigned unrelated, const std::vector<std::string> &wideListings, rt::SourceAvailability &availability)
{
    using enum m::RecordKind;
    const auto alternatives = static_cast<unsigned>(wideListings.size());
    const auto started = Clock::now();
    write(owner, "wide-root", {record(Recording, wideRecording)});
    for (unsigned base = 0; base < unrelated + alternatives; base += 250) {
        std::vector<d::CatalogueItem> rows;
        for (unsigned n = base; n < std::min(base + 250, unrelated + alternatives); ++n) {
            if (n < unrelated) {
                // A bounded library mixture of a held release track, its local
                // file, and periodic public catalogue alternatives.
                const auto r = id("recording"), t = id("track"), f = id("file");
                rows.push_back(record(Recording, r));
                rows.push_back(release(id("release"), t));
                rows.push_back(file(f));
                availability.localFiles.insert(f);
                rows.push_back(link(id("link"), origin, t, "plays-recording", r));
                rows.push_back(link(id("link"), origin, f, "file-of", t));
                if (n % 4 == 0) {
                    const auto remote = id("listing");
                    rows.push_back(listing(remote, "beta"));
                    allow(availability, remote, route("conn-beta", "beta"));
                    rows.push_back(link(id("link"), origin, remote, "listing-of", t));
                }
            } else {
                const auto &remote = wideListings[n - unrelated];
                rows.push_back(listing(remote, "wide"));
                rows.push_back(link(id("link"), origin, remote, "listing-of", wideRecording));
            }
        }
        write(owner, "populate-" + std::to_string(base), std::move(rows));
    }
    std::cout << "population unrelated=" << unrelated << " alternatives=" << alternatives
              << " ms=" << ms(Clock::now() - started) << '\n';
}

const rt::SourceDecision &expect(const rt::SourceDecisions &window, std::size_t slot,
    rt::SourceReason reason, const std::string &actual, std::string_view connection = {})
{
    require(window[slot].has_value(), "Missing decision for an occurrence");
    const auto &decision = *window[slot];
    require(decision.reason == reason, "Unexpected source decision reason for slot " + std::to_string(slot));
    require((decision.actual ? decision.actual->accepted.id : "") == actual,
        "Unexpected accepted source in slot " + std::to_string(slot));
    require(decision.connection.value_or("") == connection, "Unexpected selected account");
    return decision;
}

struct Timings {
    rt::SourceDecisions decisions;
    double fresh, p50, p99, max;
    bool offFrontend;
};

Timings lookup(CoreClient &client, const rt::SourceWindow &window, const rt::SourceAvailability &availability,
    const rt::SourcePreferences &preferences, unsigned repeats = 1)
{
    const auto result = await<Async::Result<Timings>>([&](auto reply) {
        client.queryValue(&client, [=, caller = QThread::currentThread()](AppCore &core) {
            Timings sample{};
            sample.offFrontend = QThread::currentThread() != caller;
            std::vector<double> elapsed;
            elapsed.reserve(repeats);
            measuringRuntime = true;
            for (unsigned i = 0; i < repeats; ++i) {
                const auto before = Clock::now();
                sample.decisions = core.playbackSources(window, availability, preferences);
                elapsed.push_back(ms(Clock::now() - before));
            }
            measuringRuntime = false;
            sample.fresh = elapsed.front();
            std::ranges::sort(elapsed);
            sample.p50 = elapsed[elapsed.size() / 2];
            sample.p99 = elapsed[elapsed.size() * 99 / 100];
            sample.max = elapsed.back();
            return sample;
        }, std::move(reply));
    });
    require(result.ok() && result.value->offFrontend, "Run the typed source decision on the runtime thread");
    require(runtimeSql == 0, "Source decisions issued SQLite statements on the runtime thread");
    return *result.value;
}

void runtimeChoices(const StoreGeneration &profile, const d::GenerationId &generation, const Example &e,
    const std::string &wide, const std::vector<std::string> &wideListings, rt::SourceAvailability available)
{
    RuntimeHost runtime(RuntimeHost::Mode::Threaded, [] { return new RuntimeTest::InertPlayback; });
    CoreClient caller(runtime);
    std::optional<bool> stopped;
    QObject::connect(&runtime, &RuntimeHost::stopped, &caller, [&](bool clean) { stopped = clean; });
    const auto close = qScopeGuard([&] {
        if (!stopped) {
            runtime.shutdown();
            (void)QTest::qWaitFor([&] { return stopped.has_value(); }, 8000);
        }
    });
    runtime.start(profile, generation);
    require(QTest::qWaitFor([&] { return caller.isReady(); }, 20000), "Threaded runtime did not become ready");

    using enum rt::SourceReason;
    const rt::OccurrenceSource bound{e.original, "conn-original", e.track};
    rt::SourceWindow window{rt::SourceOccurrence{"first", e.recording, bound, e.edition},
        rt::SourceOccurrence{"repeat", e.recording, rt::OccurrenceSource{e.privateListing, "conn-private", {}}, {}},
        rt::SourceOccurrence{"metadata-only", e.noMatch, rt::OccurrenceSource{e.unproved, "conn-private", {}}, {}}};
    allow(available, e.original, route("conn-original", "alpha"));
    allow(available, e.privateListing, route("conn-private", "alpha", "account-one"));
    allow(available, e.otherService, route("conn-beta", "beta"));
    allow(available, e.unproved, route("conn-private", "alpha", "account-one"));
    available.localFiles.insert(e.local);
    const rt::SourcePreferences normal{false, {{"beta", 0}, {"alpha", 1}}};

    const auto first = lookup(caller, window, available, normal, 3000);
    const auto &boundResult = expect(first.decisions, 0, Original, e.original, "conn-original");
    require(boundResult.occurrence == "first" && boundResult.original == bound,
        "Playback decision did not preserve original occurrence coordinates");
    require(boundResult.actual->accepted.bindings[boundResult.binding].links == std::vector{e.originalLink},
        "Playback decision dropped the original binding's acceptance witness");
    expect(first.decisions, 1, Original, e.privateListing, "conn-private");
    expect(first.decisions, 2, Unavailable, "");

    auto withoutConnection = window;
    withoutConnection[0]->original->connection.reset();
    withoutConnection[1]->original->connection.reset();
    const auto preferredRoutes = lookup(caller, withoutConnection, available, normal).decisions;
    require(preferredRoutes[0] && preferredRoutes[0]->reason == Original,
        "An eligible original public listing lost priority when its occurrence carried no connection");
    const auto &publicResult = expect(preferredRoutes, 0, Original, e.original, "conn-original");
    require(publicResult.original == withoutConnection[0]->original,
        "Choosing a connection changed the occurrence's original binding");
    expect(preferredRoutes, 1, Original, e.privateListing, "conn-private");

    auto otherAccount = available;
    allow(otherAccount, e.privateListing, route("other-account", "alpha", "account-two"));
    expect(lookup(caller, withoutConnection, otherAccount, normal).decisions, 1, LocalAlternative, e.local);
    auto denied = route("ungranted", "alpha", "account-one");
    denied.accountMatched = false;
    allow(otherAccount, e.privateListing, std::move(denied));
    expect(lookup(caller, withoutConnection, otherAccount, normal).decisions, 1, LocalAlternative, e.local);

    auto preferLocal = normal;
    preferLocal.preferLocal = true;
    expect(lookup(caller, window, available, preferLocal).decisions, 0, PreferLocal, e.local);
    available.localFiles.erase(e.local);
    available.localFiles.insert(e.otherLocal);
    const auto pinned = lookup(caller, window, available, preferLocal).decisions;
    require(pinned[0] && pinned[0]->actual && pinned[0]->actual->accepted.id != e.otherLocal,
        "An edition pin admitted the local file from a different same-title release");
    expect(pinned, 0, Original, e.original, "conn-original");

    allow(available, e.original, route("other-public-account", "alpha"));
    available.listings[e.original].bound.erase("conn-original"); // Retired or otherwise ineligible.
    expect(lookup(caller, window, available, normal).decisions, 0, Unavailable, "");
    available.localFiles.insert(e.local);
    expect(lookup(caller, window, available, normal).decisions, 0, LocalAlternative, e.local);

    window[0]->pinnedRelease.reset();
    available.localFiles.erase(e.local);
    available.localFiles.erase(e.otherLocal);
    allow(available, e.privateListing, route("wrong-private-account", "alpha", "account-two"));
    available.listings[e.privateListing].bound.erase("conn-private");
    const auto fallback = lookup(caller, window, available, normal).decisions;
    expect(fallback, 0, ServiceAlternative, e.otherService, "conn-beta");
    expect(fallback, 1, ServiceAlternative, e.otherService, "conn-beta");
    const rt::SourcePreferences alphaFirst{false, {{"alpha", 0}, {"beta", 1}}};
    expect(lookup(caller, window, available, alphaFirst).decisions, 0,
        ServiceAlternative, e.otherService, "conn-beta");
    allow(available, e.privateListing, route("conn-private", "alpha", "account-one"));
    expect(lookup(caller, window, available, alphaFirst).decisions,
        0, ServiceAlternative, e.privateListing, "conn-private");

    rt::SourceWindow wideWindow;
    for (std::size_t slot = 0; slot < wideWindow.size(); ++slot)
        wideWindow[slot] = rt::SourceOccurrence{"wide-" + std::to_string(slot), wide, {}, {}};
    require(!wideListings.empty(), "Missing wide-candidate oracle");
    const auto &onlyAvailable = wideListings.back();
    allow(available, onlyAvailable, route("conn-wide", "wide"));
    const auto large = lookup(caller, wideWindow, available, normal, 3000);
    for (std::size_t slot = 0; slot < wideWindow.size(); ++slot)
        expect(large.decisions, slot, ServiceAlternative, onlyAvailable, "conn-wide");

    require(first.p99 < 2 && large.p99 < 2, "Runtime decision p99 exceeded the 2 ms target");
    const auto report = [](std::string_view name, const Timings &sample) {
        std::cout << "runtime " << name << " fresh/p50/p99/max milliseconds="
                  << sample.fresh << '/' << sample.p50 << '/' << sample.p99 << '/' << sample.max
                  << " SQL statements=" << runtimeSql << '\n';
    };
    report("ordinary", first);
    report("wide", large);
    runtime.shutdown();
    require(QTest::qWaitFor([&] { return stopped.has_value(); }, 8000) && *stopped, "Runtime failed to drain");
}

d::CrossStoreCommand mixed(const Example &example, const std::string &origin, d::CatalogueItem revision)
{
    using enum m::RecordKind;
    const auto history = id("history");
    const auto listener = id("listener");
    auto at = object({{"utc", number(1000)}, {"precision", text("millisecond")}, {"anchor", text("start")}});
    return {"mixed-source-retraction", {batch({std::move(revision)}), example.recording,
        {record(History, history, {{"listener", text(listener)}, {"kind", text("native")}}),
         record(Listen, id("listen"), {{"history", text(history)}, {"recording", text(example.recording)},
             {"witness", text("native-player")}, {"origin", text(origin)}, {"at", std::move(at)}})}}};
}

void commitBoundary(muzaiten::test::ProcessCoordinator &process, const d::HistoryPath &path,
    const Example &e, const std::string &origin)
{
    auto &owner = *process;
    const auto snapshot = owner.sourceIndex();
    const auto rejected = id("link");
    auto change = mixed(e, origin, link(rejected, origin, e.privateListing, "listing-of", e.alias,
        "retracted", e.privateLink));

    atHistoryReceipt = false;
    holdHistoryReceipt = true;
    bool receiptReleased = false;
    const auto unblock = qScopeGuard([&] {
        if (!receiptReleased) resumeReceipt.release();
    });
    auto lost = std::make_unique<QObject>();
    bool callback = false;
    take(owner.submit(lost.get(), change, [&](auto) { callback = true; }));
    lost.reset();
    require(QTest::qWaitFor([&] { return atHistoryReceipt.load(); }, 8000),
        "History receipt never reached the post-Core-commit boundary");
    const auto postCommit = owner.sourceIndex();
    require(postCommit != snapshot && postCommit->revision() == snapshot->revision() + 1,
        "Mixed Core commit did not publish before the blocked History receipt");
    require(contains(*snapshot, e.recording, e.privateListing)
        && !contains(*postCommit, e.recording, e.privateListing)
        && !contains(*postCommit, e.alias, e.privateListing),
        "Retracted source survived publication, or a retained snapshot changed");
    require(postCommit->find(e.recording) == postCommit->find(e.alias),
        "One snapshot contains inconsistent entries for the same component");

    resumeReceipt.release();
    receiptReleased = true;
    const auto retry = take(submit<d::CrossStoreOutcome>(owner, change));
    require(retry.replayed && !callback && owner.sourceIndex() == postCommit,
        "Lost-reply replay did source work or returned a second result");
    compare(owner, e.recording);

    const auto recover = link(id("link"), origin, e.privateListing, "listing-of", e.alias, "accepted", rejected);
    denyCoreCommit = true;
    const auto refused = submit<d::CoreCommandOutcome>(owner, d::CoreCommand{"commit-denied", batch({recover}), {}});
    require(!refused && refused.error().code == d::CoreErrorCode::Storage && !denyCoreCommit,
        "Expected a failed SQLite COMMIT after preparing the source projection");
    require(owner.sourceIndex() == postCommit, "Rolled-back candidate escaped to runtime readers");
    compare(owner, e.alias);

    verifyReopen(process, path, {e.recording, e.alias});
    const auto recovered = write(*process, "commit-denied", {recover});
    require(recovered.changed && !recovered.replayed && contains(*process->sourceIndex(), e.alias, e.privateListing),
        "The refused transaction's ID or source state survived retry");
}

void aliasesAndTrust(muzaiten::test::ProcessCoordinator &owner, const d::HistoryPath &path,
    const Example &e, const std::string &origin)
{
    using enum m::RecordKind;
    const auto before = owner->sourceIndex();
    const auto split = id("link");
    write(*owner, "split", {link(split, origin, e.alias, "same-as", e.recording, "retracted", e.sameAs)});
    const auto separated = owner->sourceIndex();
    require(separated != before && separated->revision() == before->revision() + 1
        && contains(*before, e.recording, e.privateListing)
        && !contains(*separated, e.recording, e.privateListing)
        && contains(*separated, e.alias, e.privateListing),
        "Split failed to remove the other recording's source or changed the retained revision");
    verifyReopen(owner, path, {e.recording, e.alias});
    write(*owner, "rejoin", {link(id("link"), origin, e.alias, "same-as", e.recording, "accepted", split)});
    require(owner->sourceIndex()->find(e.alias) == owner->sourceIndex()->find(e.recording)
        && contains(*owner->sourceIndex(), e.recording, e.privateListing), "Merge did not restore the grouped index");
    verifyReopen(owner, path, {e.recording, e.alias});

    const auto aliasTrack = id("track"), added = id("listing"), otherRelease = id("release");
    const auto bridge = id("link");
    write(*owner, "track-alias", {release(otherRelease, aliasTrack), listing(added, "beta"),
        link(id("link"), origin, added, "listing-of", aliasTrack),
        link(bridge, origin, aliasTrack, "same-as", e.track)});
    auto trackVersion = owner->sourceIndex();
    require(contains(*trackVersion, e.recording, added), "Track alias did not bring its source into the group");
    compare(*owner, e.recording);
    write(*owner, "track-split", {link(id("link"), origin, aliasTrack, "same-as", e.track, "retracted", bridge)});
    require(contains(*trackVersion, e.recording, added) && !contains(*owner->sourceIndex(), e.recording, added),
        "Track alias split did not invalidate play paths");

    const auto trusted = owner->sourceIndex();
    const auto trust = [&](std::string name, d::UserTrust decision) {
        take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{
            std::move(name), d::SetOriginTrust{origin, decision}, {}}));
    };
    trust("revoke", d::UserTrust::Revoke);
    require(!owner->sourceIndex()->find(e.recording) && trusted->find(e.recording),
        "Trust revocation still exposes sources from that origin");
    verifyReopen(owner, path, {e.recording, e.alias});
    trust("grant-again", d::UserTrust::Grant);
    require(contains(*owner->sourceIndex(), e.recording, e.privateListing), "Trust grant failed to restore sources");
    verifyReopen(owner, path, {e.recording, e.alias});

    const auto wideRoot = id("recording"), wideFile = id("file");
    std::vector<d::CatalogueItem> rows{record(Recording, wideRoot), file(wideFile),
        link(id("link"), origin, wideFile, "file-of", wideRoot)};
    std::vector<std::string> members;
    for (unsigned i = 0; i < 127; ++i) {
        auto member = id("recording");
        rows.push_back(record(Recording, member));
        rows.push_back(link(id("link"), origin, member, "same-as", wideRoot));
        members.push_back(std::move(member));
    }
    write(*owner, "wide-alias-component", std::move(rows));
    const auto group = owner->sourceIndex()->find(wideRoot);
    require(group && std::ranges::all_of(members, [&](const auto &member) {
        return owner->sourceIndex()->find(member) == group;
    }), "Wide component does not share one projected recording");
    verifyReopen(owner, path, {wideRoot, members.back()});
}

void listingDisclosure(muzaiten::test::ProcessCoordinator &process, const d::HistoryPath &path,
    const std::string &origin, std::string instance)
{
    auto &owner = *process;
    using enum m::RecordKind;
    const auto recording = id("recording"), listingId = id("listing");
    write(owner, "undisclosed-" + listingId, {record(Recording, recording),
        record(Listing, listingId, {{"service", text("alpha")}, {"key", text(listingId)}, {"scope", text("account")}}),
        link(id("link"), origin, listingId, "listing-of", recording)});
    const auto prior = owner.sourceIndex();
    const auto held = prior->find(recording);
    require(held && !std::get<d::ListingSourceAddress>(held->sources.front().address).instance,
        "An unobserved private instance should be absent");

    write(owner, "disclosed-" + listingId, {record(Listing, listingId, {{"service", text("alpha")},
        {"key", text(listingId)}, {"scope", text("account")}, {"instance", text(instance)}})});
    const auto snapshot = owner.sourceIndex();
    const auto disclosed = snapshot->find(recording);
    require(snapshot->revision() == prior->revision() + 1 && disclosed
        && std::get<d::ListingSourceAddress>(disclosed->sources.front().address).instance == instance
        && !std::get<d::ListingSourceAddress>(held->sources.front().address).instance,
        "Completing a listing instance left stale private coordinates in the source index");

    const rt::SourceWindow window{rt::SourceOccurrence{"play", recording,
        rt::OccurrenceSource{listingId, "conn", {}}, {}}};
    rt::SourceAvailability matching, different;
    allow(matching, listingId, route("conn", "alpha", instance));
    allow(different, listingId, route("conn", "alpha", "other-instance"));
    expect(rt::decideSources(snapshot, window, matching, {}), 0, rt::SourceReason::Original, listingId, "conn");
    expect(rt::decideSources(snapshot, window, different, {}), 0, rt::SourceReason::Unavailable, "");

    projections = 0;
    write(owner, "different-" + listingId, {listing(listingId, "alpha", "different-account")});
    require(owner.sourceIndex() == snapshot && projections == 0,
        "An unaccepted member claim changed the held listing instance");
    verifyReopen(process, path, {recording});
    const auto reopened = process->sourceIndex();
    expect(rt::decideSources(reopened, window, matching, {}), 0, rt::SourceReason::Original, listingId, "conn");
    expect(rt::decideSources(reopened, window, different, {}), 0, rt::SourceReason::Unavailable, "");
}

void measureChange(d::DomainCoordinator &owner, std::string_view tier, const std::string &recording,
    const std::string &origin)
{
    const auto added = id("file");
    const auto command = std::string(tier) + "-one-source";
    auto prior = owner.sourceIndex();
    const auto heapBefore = allocated(), rssBefore = resident();
    projections = sourceWrites = 0;
    const auto start = Clock::now();
    write(owner, command, {file(added), link(id("link"), origin, added, "file-of", recording)});
    const auto wall = ms(Clock::now() - start);
    auto newSnapshot = owner.sourceIndex();
    const auto heapBoth = allocated(), rssBoth = resident();
    require(newSnapshot != prior && !contains(*prior, recording, added) && contains(*newSnapshot, recording, added),
        "Old and new snapshots failed to isolate a committed change");
    require(projections > 0 && projections < 20, "Narrow update projected unrelated recordings");
    const auto calls = projections.load();
    const auto writes = sourceWrites.load();
    require(writes == 1, "Narrow update wrote more than one source group");
    prior.reset();
    const auto beforeNoop = Clock::now();
    write(owner, command + "-no-op", {});
    const auto noop = ms(Clock::now() - beforeNoop);
    const auto heapOne = allocated(), rssOne = resident();
    require(owner.sourceIndex() == newSnapshot && projections == calls && sourceWrites == writes,
        "No-op rebuilt or rewrote a source projection");
    std::cout << tier << " one-source ms=" << wall << " inbound link reads=" << calls
              << " source writes=" << writes << " no-op ms=" << noop << " no-op reads/writes=0/0"
              << " allocated bytes before/both/after=" << heapBefore << '/' << heapBoth << '/' << heapOne
              << " RSS bytes before/both/after=" << rssBefore << '/' << rssBoth << '/' << rssOne << '\n';
}

std::uintmax_t fileBytes(const std::filesystem::path &path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error == std::errc::no_such_file_or_directory) return 0;
    if (error) throw std::system_error(error);
    return size;
}

muzaiten::test::ProcessCoordinator timedOpen(const AppPaths::Profile &profile, const d::GenerationId &generation,
    bool migrating)
{
    projections = graphSeeds = sourceLoads = sourceWrites = 0;
    const auto heap = allocated(), rss = resident();
    const auto path = take(d::HistoryPath::checked(profile, generation));
    const auto database = QFile::encodeName(QDir(profile.data).filePath(u"generations/"_s
        + QString::fromStdString(generation.text()) + u"/core.sqlite"_s)).toStdString();
    const auto wal = database + "-wal";
    const auto dbBytes = fileBytes(database), walBytes = fileBytes(wal);
    const auto start = Clock::now();
    auto owner = open(path, d::DomainOpen::ExistingPair);
    const auto elapsed = ms(Clock::now() - start);
    std::cout << (migrating ? "migration" : "reopen") << " ms=" << elapsed
              << " inbound link reads=" << projections << " graph walks=" << graphSeeds
              << " source reads/writes=" << sourceLoads << '/' << sourceWrites
              << " DB bytes before/ready=" << dbBytes << '/' << fileBytes(database)
              << " WAL bytes before/ready=" << walBytes << '/' << fileBytes(wal)
              << " allocated bytes before/ready=" << heap << '/' << allocated()
              << " RSS bytes before/ready=" << rss << '/' << resident() << '\n';
    require(sourceLoads == 1 && (migrating ? graphSeeds == 1
        : graphSeeds == 0 && projections == 0 && sourceWrites == 0),
        "Unexpected source hydration work at ordinary coordinator readiness");
    return owner;
}

int inspect(int argc, char **argv)
{
    require(argc >= 4 && qputenv("MUZAITEN_STATE_ROOT", argv[2]), "Expected isolated profile and generation");
    const auto generation = take(d::GenerationId::parse(argv[3]));
    denyCoreCommit = qEnvironmentVariableIsSet("MZT_TEST_DENY_SOURCE_COMMIT");
    auto owner = timedOpen(StoreGeneration::select().profile(), generation, std::string_view(argv[1]) == "--migrate");
    for (int i = 4; i < argc; ++i) compare(*owner, argv[i]);
    return 0;
}

int qualify(unsigned unrelated, unsigned alternatives)
{
    QTemporaryDir root;
    require(root.isValid() && qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8()), "Missing private test root");
    const auto profile = StoreGeneration::select();
    const auto &dirs = profile.profile();
    require(dirs.root == root.path() && dirs.data == root.filePath(u"data"_s)
        && dirs.state == root.filePath(u"state"_s) && dirs.cache == root.filePath(u"cache"_s)
        && dirs.config == root.filePath(u"config"_s), "Runtime qualification must use isolated state");
    const auto generation = d::GenerationId::mint();
    const auto path = take(d::HistoryPath::checked(profile.profile(), generation));
    auto owner = open(path, d::DomainOpen::InitializePair);
    require(!owner->sourceIndex()->find(id("recording")), "Fresh source index was not empty");
    const Example e;
    const auto origin = id("origin");
    take(submit<d::CoreCommandOutcome>(*owner, d::CoreCommand{"grant", d::SetOriginTrust{
        origin, d::UserTrust::Grant}, {}}));
    write(*owner, "sources", e.records(origin));

    auto current = owner->sourceIndex();
    for (const auto &source : {e.local, e.otherLocal, e.original, e.privateListing, e.otherService})
        require(contains(*current, e.recording, source), "Missing accepted source");
    for (const auto &source : {e.unproved, e.candidate, e.denied, e.conflict})
        require(!contains(*current, e.recording, source), "Proposed, negative, or conflicted binding became a source");
    compare(*owner, e.recording);
    compare(*owner, e.alias);

    using enum m::RecordKind;
    const auto evidenceId = id("evidence");
    const auto evidence = record(Evidence, evidenceId, {{"subject", text(e.noMatch)}, {"kind", text("private-metadata/1")},
        {"value", object({{"source", object({{"listing", text(e.unproved)}})},
            {"fields", object({{"title", text("Same Title")}})}})},
        {"origin", text(origin)}, {"attribution", object({{"scope", text("private")}})},
        {"method", text("manual")}, {"at", number(1)}});
    projections = sourceWrites = 0;
    const auto observation = write(*owner, "metadata", {evidence});
    const auto replayed = write(*owner, "metadata", {evidence});
    const auto duplicate = write(*owner, "metadata-new-receipt", {evidence});
    require(observation.changed && replayed.replayed && !duplicate.changed, "Incorrect metadata/replay receipts");
    require(owner->sourceIndex() == current && !current->find(e.noMatch) && projections == 0 && sourceWrites == 0,
        "Metadata without a trusted recording binding did source index work");
    current.reset();

    commitBoundary(owner, path, e, origin);
    aliasesAndTrust(owner, path, e, origin);
    listingDisclosure(owner, path, origin, "account-one");
    listingDisclosure(owner, path, origin, "");
    measureChange(*owner, "small", e.recording, origin);
    const auto wide = id("recording");
    std::vector<std::string> wideListings(alternatives);
    std::ranges::generate(wideListings, [] { return id("listing"); });
    rt::SourceAvailability libraryAvailability;
    populate(*owner, origin, wide, unrelated, wideListings, libraryAvailability);
    measureChange(*owner, "large", e.recording, origin);
    compare(*owner, wide);

    owner.reset();
    owner = timedOpen(dirs, generation, false);
    require(contains(*owner->sourceIndex(), e.recording, e.original)
        && contains(*owner->sourceIndex(), wide, wideListings.back()),
        "Reopened writer did not publish the existing catalogue at readiness");
    compare(*owner, e.alias);
    owner.reset();

    runtimeChoices(profile, generation, e, wide, wideListings, std::move(libraryAvailability));
    std::cout << "Accepted source index qualification passed\n";
    return 0;
}

}

int main(int argc, char **argv)
{
    QApplication application(argc, argv);
    sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument));
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--measure") return qualify(20000, 768);
        if (argc > 2 && (std::string_view(argv[1]) == "--migrate" || std::string_view(argv[1]) == "--reopen"))
            return inspect(argc, argv);
        require(argc == 1, "Unexpected source qualification arguments");
        return qualify(250, 96);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
