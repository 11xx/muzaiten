#include "core/MediaRef.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionProcess.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSettings.h"
#include "native/Crypto.h"
#include "native/Deadline.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlaybackSessionEvent.h"

#if defined(__unix__) || defined(__APPLE__)
#include <sys/stat.h>
#include <utime.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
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

bool appendToFile(const fs::path &path, std::string_view data)
{
    std::ofstream out(path, std::ios::binary | std::ios::app);
    if (!out) return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return static_cast<bool>(out);
}

std::string repeatStr(std::string_view unit, std::size_t count)
{
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) out.append(unit);
    return out;
}

bool vecContains(const std::vector<std::string> &v, std::string_view needle)
{
    return std::ranges::find(v, needle) != v.end();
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

struct ArgumentFile {
    std::size_t index;
    fs::path path;
};

// The stored approval format. Values must stay equal across host versions for unaffected manifests.
std::string approvalFingerprint(const fs::path &manifest, const fs::path &executable,
                                const std::vector<ArgumentFile> &files)
{
    nj::Sha256Hasher hash;
    const auto addPathAndDigest = [&](const fs::path &path) {
        const auto digest = nj::sha256Bytes(nt::readFile(path).value_or(std::string{}));
        hash.update(fs::canonical(path).string());
        hash.update(std::string_view("\0", 1));
        hash.update(std::span<const std::uint8_t>(digest));
    };
    hash.update(nt::readFile(manifest).value_or(std::string{}));
    hash.update(std::string_view("\0", 1));
    addPathAndDigest(executable);
    for (const auto &file : files) {
        hash.update(std::string_view("\0arg\0", 5));
        hash.update(std::to_string(file.index));
        hash.update(std::string_view("\0", 1));
        addPathAndDigest(file.path);
    }
    return hash.finalizeHex();
}

bool writeArgumentManifest(const fs::path &path, const std::string &id, const fs::path &executable,
                           const std::vector<std::string> &arguments)
{
    return nt::writeFile(path, nj::Json{
        {"manifest_version", 1},
        {"id", id},
        {"name", "Argument Fixture"},
        {"version", "1.0"},
        {"executable", executable.string()},
        {"args", arguments},
        {"protocol_versions", nj::Json::array({1})},
        {"capabilities", nj::Json::array({"actions", "media.resolve", "playback.report"})},
        {"actions", nj::Json::array({nj::Json{
            {"id", "fixture"}, {"label", "Fixture"}, {"placement", "extensions-menu"}, {"input", "none"},
        }})},
    }.dump());
}

struct ActionReplies {
    std::vector<Async::Result<ActionResult>> values;
};

class Fixture {
public:
    nt::TempDir directory{"muzaiten-ext-host-"};
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    Fixture()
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

    ~Fixture()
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

    fs::path executable(const std::string &id) const { return directory.filePath("bin/" + id + ".py"); }
    fs::path extensionState(const std::string &id) const { return fs::path(paths.stateRoot) / id; }
    fs::path manifestPath(const std::string &id) const
    {
        return fs::path(paths.manifestDirs.front()) / (id + ".extension.json");
    }

    bool add(const std::string &id, const std::string &fault = {}, nj::Json optional = nj::Json::array(),
             bool sessions = false, const nj::Json &extraRequired = nj::Json::array())
    {
        const fs::path source = sessions
            ? (fs::path(fixturePath()).parent_path() / "extension_session_fixture.py")
            : fs::path(fixturePath());
        if (!nt::copyFile(source, executable(id))) return false;
        std::error_code ec;
        fs::permissions(executable(id), fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        nj::Json arguments = nj::Json::array({"--id", id});
        if (!fault.empty()) {
            arguments.push_back("--fault");
            arguments.push_back(fault);
        }
        nj::Json required = nj::Json::array({"actions", "media.resolve", "playback.report"});
        for (const auto &cap : extraRequired) required.push_back(cap);
        nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Offline fixture"},
            {"version", "1.0"},
            {"executable", executable(id).string()},
            {"args", arguments},
            {"protocol_versions", nj::Json::array({1})},
            {"requires_features", nj::Json::array({"stream-transport"})},
            {"optional_features", nj::Json::array({"prefetch"})},
            {"capabilities", required},
            {"actions", nj::Json::array({nj::Json{
                {"id", "fixture"},
                {"label", "Fixture"},
                {"placement", "extensions-menu"},
                {"input", "none"},
            }})},
        };
        if (!optional.empty()) manifest["optional_capabilities"] = std::move(optional);
        return nt::writeFile(manifestPath(id), manifest.dump());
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

    bool close()
    {
        if (!host) return true;
        auto closed = std::make_shared<bool>(false);
        host->shutdown(std::chrono::milliseconds(2000), [closed](bool) { *closed = true; });
        const bool completed = nt::waitFor([closed] { return *closed; }, 5000);
        host.reset();
        return completed;
    }

    std::optional<ExtensionStatus> status(const std::string &id) const
    {
        for (const auto &value : host->extensions()) {
            if (value.id == id) return value;
        }
        return std::nullopt;
    }

    nj::Json command(const std::string &verb, const std::string &id, nj::Json args = nj::Json::object())
    {
        args["id"] = id;
        return host->handleIpc("extensions-" + verb, args);
    }

    bool accepted(const std::string &verb, const std::string &id, nj::Json args = nj::Json::object())
    {
        return nj::getBool(command(verb, id, std::move(args)), "ok");
    }

    bool update(const std::string &id)
    {
        std::optional<bool> result;
        host->approveUpdate(id, {}, [&](bool ok, std::string) { result = ok; });
        return nt::waitFor([&] { return result.has_value(); }, 5000) && *result;
    }

    int fixtureLines(const std::string &id, const std::string &fileName) const
    {
        const auto text = nt::readFile(extensionState(id) / fileName);
        if (!text) return 0;
        return static_cast<int>(std::ranges::count(*text, '\n'));
    }

    int launches(const std::string &id) const { return fixtureLines(id, "launches"); }

    std::optional<ExtensionConnectionStatus> connection(const std::string &id) const
    {
        if (const auto value = status(id)) {
            for (const auto &row : value->connections) {
                if (!row.retired) return row;
            }
        }
        return std::nullopt;
    }

    bool retained(const std::string &id, std::int64_t expected) const
    {
        const auto value = status(id);
        return value && value->outboxBacklog == expected && (expected == 0 || value->oldestUnackedMs > 0);
    }

    std::shared_ptr<ActionReplies> invoke(const std::string &id, const nj::Json &input = nj::Json::object())
    {
        auto replies = std::make_shared<ActionReplies>();
        host->invokeAction(id, "fixture", input, [replies](Async::Result<ActionResult> result) {
            replies->values.push_back(std::move(result));
        });
        return replies;
    }

    void session(const std::string &id)
    {
        PlaybackSessionEvent event;
        event.sessionId = id + ".session";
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
        if (!nt::fileExists(path)) return -1;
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
};

} // namespace

class ExtensionHostTest final {
public:
    NT_SUITE(ExtensionHostTest)
    NT_CASE(disabledIntrospectionDoesNotStartCode)
    NT_CASE(compatibilityChangePreventsLaunch)
    NT_CASE(changedExecutableRequiresApprovalBeforeAction)
    NT_CASE(restartVerifiesBeforePublishingGrants)
    NT_CASE(disabledChangedExecutableWithSavedConnectionApprovesCleanly)
    NT_DATA_CASE(restartWaitsForAccountIdentity)
    NT_CASE(disableRequiresAcknowledgementAndRestartRetainsReports)
    NT_CASE(foreignAckBelowCommittedOwnSequenceIsRejected)
    NT_CASE(shutdownBudgetReportsUnclean)
    NT_CASE(optionalGrantsRequireExplicitApprovalForTheFingerprint)
    NT_CASE(manifestServicesAndServiceItemsValidation)
    NT_CASE(finiteQueueReplay)
    NT_CASE(finiteQueueReplayBounds)
    NT_CASE(directionalRequestsAndConnectionRetirement)
    NT_CASE(reportActionsPinBindingAndLetHeldHelpersSleep)
    NT_CASE(durableWakeRespectsDisableAndCurrentBinding)
    NT_CASE(activeWorkHasABoundedIdleHold)
    NT_CASE(catalogueRoutePreventsIdleStop)
    NT_CASE(manifestSettingsValidation)
    NT_CASE(extensionSettingsPersistenceUpgradeAndRestart)
    NT_CASE(replaceProcessDuringIdleStoppingDrainsIdleMediaRequests)
    NT_CASE(fingerprintIncludesScriptArgsAndCacheInvalidatesOnChange)
    NT_CASE(fingerprintIncludesCodeNamedByOptions)
    NT_CASE(fingerprintIsStableForOtherArguments)
    NT_CASE(fingerprintHashesALinkedScriptOnce)
    NT_CASE(changedOptionScriptRequiresApprovalBeforeLaunch)
    NT_CASE(storedApprovalsAskOnlyForNewlyCoveredScripts)
    NT_CASE(artworkPinRootAllowsSymlinkedAncestorAndRejectsSymlinkLeaf)
    NT_CASE(secretsWipeAndPassphraseAreCowSafeAndGuardDeleteIfEqual)
    NT_END_SUITE()

    void initTestCase()
{
    const std::string fp = fixturePath();
    NT_VERIFY2(isExecutableFile(fp), fp);
}

    void finiteQueueReplay()
{
    using namespace ExtensionCatalogue;
    using Step = Wire::QueueReplay::Step;
    const auto member = [](const std::string &key, const std::string &occurrence) {
        Item item;
        item.source.ref = {"example", "video", key};
        item.occurrenceKey = occurrence;
        return item;
    };
    const auto a = member("song", "a"), b = member("song", "b");
    const auto c = member("other", {}), d = member("song", "d");
    const auto page = [](std::vector<Item> items, std::string next = {}) {
        Wire::Decoded result;
        result.collectionKind = "finite";
        result.ordering = "manual";
        result.content.emplace<Item>();
        result.detailItems = std::move(items);
        result.next = std::move(next);
        return result;
    };
    Wire::Pagination source;
    auto first = page({a, b}, "first");
    NT_VERIFY(source.accept(first).empty());
    NT_VERIFY(!source.canRestart());
    source.forkQueue(first.detailItems);
    // Removing an occurrence from Queue must never change the saved source prefix.
    first.detailItems.erase(first.detailItems.begin());
    auto second = page({b, c, c}, "expired");
    NT_VERIFY(source.accept(second).empty());
    NT_COMPARE(source.rows, 4);
    NT_VERIFY(source.canRestart());
    Wire::QueueReplay replay;
    auto start = page({a}, "new1");
    NT_COMPARE(replay.advance(source, start), Step::More);
    auto middle = page({a, b, c}, "new2");
    NT_COMPARE(replay.advance(source, middle), Step::More);
    auto last = page({c, d}, "new3");
    NT_COMPARE(replay.advance(source, last), Step::Deliver);
    NT_COMPARE(last.detailItems.size(), std::size_t{1});
    NT_COMPARE(last.detailItems.front().occurrenceKey, d.occurrenceKey);
    NT_VERIFY(replay.fresh.canRestart());
    NT_COMPARE(replay.fresh.rows, 5);
    NT_COMPARE(source.rows, 4);
    NT_VERIFY(!source.cursors.contains(last.next));

    auto changed = a;
    changed.source.ref.service = "elsewhere";
    auto withoutKey = a;
    withoutKey.occurrenceKey.clear();
    for (auto bad : {page({b, a, c, c, d}), page({changed, b, c, c, d}),
                     page({withoutKey, b, c, c, d}), page({a, b, c, d}), page({a, b, c}),
                     page({}, "another")}) {
        NT_COMPARE(Wire::QueueReplay{}.advance(source, bad), Step::Reject);
    }
    auto same = page({a, b, c, c});
    same.ordering = "newest-first";
    NT_COMPARE(Wire::QueueReplay{}.advance(source, same), Step::Reject);
    same.ordering = "manual";
    same.collectionKind = "generated";
    NT_COMPARE(Wire::QueueReplay{}.advance(source, same), Step::Reject);
    same.collectionKind = "finite";
    NT_COMPARE(Wire::QueueReplay{}.advance(source, same), Step::Deliver);
    NT_VERIFY(same.detailItems.empty());

    const ExtensionServiceItem playable{"recording", "example", "video"};
    const nj::Json track{{"item", "song"}, {"occurrence_key", "a"}};
    Wire::Pagination seed;
    seed.seedQueue(nj::Json::array({track, track}), playable);
    NT_VERIFY(!seed.canRestart());
    seed.seedQueue(nj::Json::array({track, nj::Json{{"item", "song"}, {"occurrence_key", "b"}}}), playable);
    NT_VERIFY(seed.canRestart());
    auto seeded = page({a, b, d});
    NT_COMPARE(Wire::QueueReplay{}.advance(seed, seeded), Step::Deliver);
    NT_COMPARE(seeded.detailItems.size(), std::size_t{1});
    NT_COMPARE(seeded.detailItems.front().occurrenceKey, d.occurrenceKey);
}

    void finiteQueueReplayBounds()
{
    using namespace ExtensionCatalogue;
    using Step = Wire::QueueReplay::Step;
    Wire::Pagination source;
    std::vector<Item> items;
    for (int i = 0; i < 700; ++i) {
        Item item;
        item.source.ref = {"example", "video", std::to_string(i)};
        items.push_back(std::move(item));
    }
    const auto page = [&](int offset, int count, std::string next) {
        Wire::Decoded result;
        result.collectionKind = "finite";
        std::get<Page>(result.content).items.assign(items.begin() + offset, items.begin() + offset + count);
        result.next = std::move(next);
        return result;
    };
    for (int i = 0; i < 675; i += 25) {
        auto part = page(i, 25, "old" + std::to_string(i));
        NT_VERIFY(source.accept(part).empty());
    }
    source.forkQueue(std::vector<Item>(items.begin(), items.begin() + 675));
    Wire::QueueReplay replay;
    for (int i = 0; i < 675; i += 25) {
        auto part = page(i, 25, "new" + std::to_string(i));
        NT_COMPARE(replay.advance(source, part), Step::More);
    }
    auto end = page(675, 25, {});
    NT_COMPARE(replay.advance(source, end), Step::Deliver);
    NT_COMPARE(std::get<Page>(end.content).items.size(), std::size_t{25});
    NT_COMPARE(replay.fresh.rows, 700);
    Wire::QueueReplay repeating;
    auto one = page(0, 1, "same"), two = page(1, 1, "same");
    NT_COMPARE(repeating.advance(source, one), Step::More);
    NT_COMPARE(repeating.advance(source, two), Step::Reject);
    Wire::QueueReplay slow;
    for (int i = 0; i < Wire::QueueReplay::maxPages; ++i) {
        auto part = page(i, 1, std::to_string(i));
        NT_COMPARE(slow.advance(source, part), i + 1 == Wire::QueueReplay::maxPages ? Step::Reject : Step::More);
    }
}

// Claim: discovery and read-only status leave default-disabled code unstarted.
// Rejects spawning a helper during introspection or a refused disabled action.
    void disabledIntrospectionDoesNotStartCode()
{
    Fixture fixture;
    const std::string id = "example.fixture";
    NT_VERIFY(fixture.directory.isValid());
    NT_VERIFY(fixture.add(id));
    NT_VERIFY(fixture.start());
    const auto status = fixture.status(id);
    NT_VERIFY(status.has_value());
    NT_COMPARE(status->state, ExtensionStatus::State::Disabled);
    const auto listed = fixture.host->handleIpc("extensions-list", nj::Json::object());
    NT_VERIFY(nj::getBool(listed, "ok"));
    NT_COMPARE(nj::getArrayOrEmpty(listed, "extensions").size(), std::size_t{1});
    const auto rejected = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] { return rejected->values.size() == 1; }, 5000));
    NT_COMPARE(rejected->values.front().status, Async::Status::Failed);
    NT_VERIFY(!nt::fileExists(fixture.extensionState(id)));
    NT_VERIFY(!nt::fileExists(fs::path(fixture.paths.dataRoot) / (id + "/fixture.wav")));
}

    void compatibilityChangePreventsLaunch()
{
    Fixture fixture;
    const std::string id = "example.fixture";
    NT_VERIFY(fixture.add(id));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(!fixture.host->needsCompatibilityReleaseCheck(id, true));

    const auto raw = nt::readFile(fixture.manifestPath(id));
    NT_VERIFY(raw.has_value());
    const auto parsed = nj::parseJson(*raw);
    NT_VERIFY(parsed.has_value() && parsed->is_object());
    nj::Json descriptor = *parsed;
    descriptor["requires_features"] = nj::Json::array({"presentation", "unlisted-private-name"});
    NT_VERIFY(nt::writeFile(fixture.manifestPath(id), descriptor.dump()));

    const auto rejected = fixture.invoke(id);
    NT_TRY_COMPARE(rejected->values.size(), std::size_t{1});
    NT_COMPARE(rejected->values.front().status, Async::Status::Failed);
    const auto status = fixture.status(id);
    NT_VERIFY(status.has_value());
    NT_COMPARE(status->state, ExtensionStatus::State::NeedsUpdate);
    NT_COMPARE(status->missingRequirements, (std::vector<std::string>{"presentation", "unknown-feature"}));
    NT_VERIFY(!fixture.host->needsCompatibilityReleaseCheck(id, false));
    NT_VERIFY(fixture.host->needsCompatibilityReleaseCheck(id, true));
    NT_VERIFY(!fixture.host->setEnabled(id, true));
    NT_VERIFY(!nt::fileExists(fixture.extensionState(id)));
}

// Claim: changing approved executable bytes prevents startup until reapproval.
// Rejects running changed code under the old pin; also exercises action items
// becoming stable extension identities after explicit reapproval.
    void changedExecutableRequiresApprovalBeforeAction()
{
    Fixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.fixture";
    NT_VERIFY(fixture.add(id));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(appendToFile(fixture.executable(id), "\n# fingerprint change\n"));
    const auto refused = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] { return refused->values.size() == 1; }, 5000));
    NT_VERIFY(!refused->values.front().ok());
    const auto st = fixture.status(id);
    NT_VERIFY(st.has_value());
    NT_COMPARE(st->state, ExtensionStatus::State::NeedsApproval);
    NT_VERIFY(!nt::fileExists(fixture.extensionState(id)));
    NT_VERIFY(!fixture.host->setEnabled(id, true));
    NT_VERIFY(fixture.update(id));
    const auto accepted = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] { return accepted->values.size() == 1; }, 5000));
    NT_VERIFY(accepted->values.front().ok());
    NT_COMPARE(accepted->values.front().value->kind, std::string("enqueue"));
    NT_COMPARE(accepted->values.front().value->tracks.size(), std::size_t{1});
    const std::string identity = MediaRef{id, "fixture"}.toUri();
    NT_COMPARE(accepted->values.front().value->tracks.front().path, identity);
}

    void restartVerifiesBeforePublishingGrants()
{
    Fixture fixture;
    const std::string id = "example.fixture";
    NT_VERIFY(fixture.add(id));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(fixture.close());
    fixture.host = std::make_unique<ExtensionHost>(fixture.paths, *fixture.settings, fixture.timing);
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value() && st->granted.empty());
    }
    NT_TRY_VERIFY(fixture.status(id).has_value() && fixture.status(id)->state == ExtensionStatus::State::Stopped);
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value() && vecContains(st->granted, "actions"));
    }
    NT_VERIFY(fixture.close());
    NT_VERIFY(appendToFile(fixture.executable(id), "\n# changed\n"));
    NT_VERIFY(fixture.start());
    const auto status = fixture.status(id);
    NT_VERIFY(status && status->state == ExtensionStatus::State::NeedsApproval);
    NT_VERIFY(status->updateAvailable && status->granted.empty());
    const auto refused = fixture.invoke(id);
    NT_TRY_COMPARE(refused->values.size(), std::size_t{1});
    NT_VERIFY(!refused->values.front().ok());
    NT_COMPARE(fixture.launches(id), 0);
}

    void disabledChangedExecutableWithSavedConnectionApprovesCleanly()
{
    Fixture fixture;
    const std::string id = "example.connected";
    NT_VERIFY(fixture.add(id, {}, nj::Json::array(), true, nj::Json::array({"connections"})));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(fixture.accepted("connect", id));
    NT_TRY_VERIFY(!fixture.host->activeConnectionId(id).empty());
    NT_VERIFY(fixture.close());

    // Simulate a profile whose state.sqlite lacks the prior approval record while
    // extensions.sqlite retains the saved account connection from the older binary.
    NT_VERIFY(fixture.settings->setSetting("extensions/approval/" + id, ""));
    NT_VERIFY(appendToFile(fixture.executable(id), "\n# local rebuild\n"));

    NT_VERIFY(fixture.start());
    NT_TRY_VERIFY(fixture.host->serviceRouting()->connectionStorage() == ServiceRoutingTable::ConnectionStorage::Loaded);
    NT_TRY_VERIFY(fixture.status(id).has_value() && fixture.status(id)->state == ExtensionStatus::State::NeedsApproval);
    const auto status = fixture.status(id);
    NT_VERIFY(status->updateAvailable);
    NT_VERIFY(status->hasMigratableSession);
    NT_VERIFY(!fixture.host->setEnabled(id, true));
    NT_VERIFY(fixture.host->lastError().contains("Local extension files changed since approval"));
    NT_VERIFY(fixture.update(id));
    NT_TRY_VERIFY(!fixture.host->activeConnectionId(id).empty());
    NT_VERIFY(fixture.close());
}

void restartWaitsForAccountIdentity_data()
{
    nt::addRow("bare-owner", false, false);
    nt::addRow("bare-admission", true, false);
    nt::addRow("pinned-owner", false, true);
    nt::addRow("pinned-admission", true, true);
}

    void restartWaitsForAccountIdentity()
{
    auto [checkAdmission, pinned] = nt::fetch<bool, bool>();
    Fixture fixture;
    const std::string id = "example.connected";
    NT_VERIFY(fixture.add(id, {}, nj::Json::array(), true, nj::Json::array({"connections"})));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(fixture.accepted("connect", id));
    NT_TRY_VERIFY(!fixture.host->activeConnectionId(id).empty());
    const std::string account = fixture.host->activeConnectionId(id);
    NT_VERIFY(fixture.close());
    fixture.host = std::make_unique<ExtensionHost>(fixture.paths, *fixture.settings, fixture.timing);
    Track track;
    track.path = MediaRef{id, "item-1"}.toUri();
    track.title = "Account Track";
    if (pinned) track.extensionConnectionId = account;
    const auto routing = fixture.host->serviceRouting();
    NT_VERIFY(routing->checkingFingerprints());
    if (checkAdmission) {
        const auto observation = fixture.host->prepareExtensionTrackObservation(track);
        NT_VERIFY(!observation);
        NT_COMPARE(observation.error(), std::string("Extension account storage is not ready"));
    } else {
        NT_VERIFY(!extensionTrackOwnerKey(track, routing.get()));
    }
    NT_VERIFY(routing->extension(id)->hasAccountConnections());
    NT_TRY_VERIFY(fixture.host->serviceRouting()->connectionStorage() == ServiceRoutingTable::ConnectionStorage::Loaded);
    const auto owner = extensionTrackOwnerKey(track, fixture.host->serviceRouting().get());
    NT_VERIFY(owner.has_value());
    NT_COMPARE(owner->account, account);
    const auto observation = fixture.host->prepareExtensionTrackObservation(track);
    NT_VERIFY(observation.has_value());
    NT_COMPARE(observation->selection()->domainSubjectIdentity().account, account);
}

// Claim: a no-ack helper retains reports, disable demands explicit backlog
// acknowledgement, and host restart/re-enable redelivers the same event keys.
// Rejects silent discard, automatic startup while disabled, or fresh keys on
// replay. The fixture's receipts count actual deliveries; accepted stays unique.
    void disableRequiresAcknowledgementAndRestartRetainsReports()
{
    Fixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string id = "example.fixture";
    NT_VERIFY(fixture.add(id, "no-ack"));
    NT_VERIFY(fixture.start());
    fixture.session(id);
    NT_VERIFY(nt::waitFor([&] { return fixture.retained(id, 2); }, 5000));
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(nt::waitFor([&] { return fixture.acceptedRows(id, true) == 2; }, 5000));
    NT_COMPARE(fixture.acceptedRows(id), std::int64_t{2});
    NT_VERIFY(!fixture.host->setEnabled(id, false));
    NT_VERIFY(!fixture.host->lastError().empty());
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Ready);
    }
    NT_VERIFY(fixture.host->setEnabled(id, false, true));
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.start());
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Disabled);
    }
    NT_VERIFY(fixture.retained(id, 2));
    NT_COMPARE(fixture.acceptedRows(id, true), std::int64_t{2});
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(nt::waitFor([&] { return fixture.acceptedRows(id, true) == 4; }, 5000));
    NT_COMPARE(fixture.acceptedRows(id), std::int64_t{2});
    NT_VERIFY(fixture.retained(id, 2));
}

// Claim: after B commits its own higher sequence, B still cannot acknowledge
// A's lower sequence as a duplicate. Rejects checking only seq <= lastAck or a
// global delivered high-water mark instead of extension-specific delivery.
    void foreignAckBelowCommittedOwnSequenceIsRejected()
{
    Fixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const std::string a = "example.a";
    const std::string b = "example.b";
    NT_VERIFY(fixture.add(a));
    NT_VERIFY(fixture.add(b, "foreign-ack-on-action"));
    NT_VERIFY(fixture.start());
    fixture.session(a);
    fixture.session(b);
    NT_VERIFY(nt::waitFor([&] { return fixture.retained(a, 2) && fixture.retained(b, 2); }, 5000));
    NT_VERIFY(fixture.host->setEnabled(b, true));
    NT_VERIFY(nt::waitFor([&] {
        return fixture.retained(b, 0) && fixture.acceptedRows(b) == 2;
    }, 5000));
    const auto invocation = fixture.invoke(b, nj::Json{{"ack_sequence", 1}});
    NT_VERIFY(nt::waitFor([&] {
        const auto value = fixture.status(b);
        return value && value->state == ExtensionStatus::State::Refused;
    }, 5000));
    {
        const auto st = fixture.status(b);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->lastError, std::string("extension_invalid_ack"));
    }
    NT_VERIFY(fixture.retained(a, 2));
    NT_VERIFY(fixture.retained(b, 0));
    NT_VERIFY(nt::waitFor([&] { return invocation->values.size() == 1; }, 5000));
    NT_VERIFY(!invocation->values.front().ok());
}

// Claim: a shutdown that cannot finish inside its budget reports unclean.
// Rejects a completion that always reports success.
    void shutdownBudgetReportsUnclean()
{
    Fixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    NT_VERIFY(fixture.start());
    auto clean = std::make_shared<std::optional<bool>>();
    fixture.host->shutdown(std::chrono::milliseconds(0), [clean](bool result) { *clean = result; });
    NT_VERIFY(nt::waitFor([&] { return clean->has_value(); }, 5000));
    NT_COMPARE(*clean, false);
}

// A legacy fingerprint grants only required methods. The same manifest can
// gain a supported optional method after explicit approval. An unsupported
// optional declaration never causes refusal or appears in the handshake.
    void optionalGrantsRequireExplicitApprovalForTheFingerprint()
{
    Fixture fixture;
    const std::string id = "example.sessions";
    const std::string refused = "example.refused";
    const std::string duplicate = "example.duplicate";
    const std::string connections = "connections";
    const std::string reserved = "ui.surface";
    NT_VERIFY(fixture.add(id, {}, nj::Json::array({connections, reserved}), true));
    NT_VERIFY(fixture.add(refused, {}, nj::Json::array(), true, nj::Json::array({reserved})));
    NT_VERIFY(fixture.add(duplicate, {}, nj::Json::array({"actions"}), true));
    fixture.settings = std::make_unique<SettingsStore>(fixture.directory.filePath("settings.sqlite").string());
    const auto manifest = ExtensionManifestReader::read(fixture.manifestPath(id).string(), {});
    NT_VERIFY(manifest.valid);
    NT_VERIFY(fixture.settings->setSetting("extensions/approval/" + id, manifest.fingerprint));
    NT_VERIFY(fixture.start());
    NT_VERIFY(!fixture.accepted("enable", refused));
    NT_VERIFY(!fixture.accepted("enable", duplicate));
    {
        const auto stRef = fixture.status(refused);
        const auto stDup = fixture.status(duplicate);
        NT_VERIFY(stRef.has_value() && stDup.has_value());
        NT_COMPARE(stRef->state, ExtensionStatus::State::Refused);
        NT_COMPARE(stDup->state, ExtensionStatus::State::Refused);
    }
    NT_COMPARE(fixture.launches(refused), 0);
    NT_COMPARE(fixture.launches(duplicate), 0);

    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->granted, manifest.status.capabilities);
    }
    NT_VERIFY(!fixture.accepted("connect", id));
    const auto denied = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] { return denied->values.size() == 1; }, 5000));
    NT_VERIFY(denied->values.front().ok());
    NT_COMPARE(denied->values.front().value->message, std::string("capability_denied"));
    NT_VERIFY(!fixture.connection(id));
    NT_VERIFY(!fixture.accepted("enable", id, nj::Json{{"grants", nj::Json::array({reserved})}}));
    NT_VERIFY(fixture.accepted("enable", id, nj::Json{{"grants", nj::Json::array({connections})}}));
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_VERIFY(vecContains(st->granted, connections));
        NT_VERIFY(!vecContains(st->granted, reserved));
    }
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.closeSettings());
    NT_VERIFY(fixture.start());
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_VERIFY(vecContains(st->granted, connections));
    }
    NT_COMPARE(fixture.launches(id), 1);

    NT_VERIFY(appendToFile(fixture.executable(id), "\n# synthetic revision\n"));
    const auto changed = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] { return changed->values.size() == 1; }, 5000));
    NT_VERIFY(!changed->values.front().ok());
    NT_COMPARE(fixture.launches(id), 1);
    NT_VERIFY(!fixture.accepted("enable", id));
    NT_VERIFY(fixture.update(id));
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_VERIFY(vecContains(st->granted, connections));
    }
}

    void reportActionsPinBindingAndLetHeldHelpersSleep()
{
    Fixture fixture;
    fixture.timing.maintenanceMs = 20;
    fixture.timing.idleMs = 800;
    const std::string id = "example.reporting";
    NT_VERIFY(fixture.add(id, "no-ack", nj::Json::array(), true, nj::Json::array({"connections", "work.status"})));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.host->setEnabled(id, true));
    NT_VERIFY(fixture.accepted("connect", id));
    NT_TRY_VERIFY(fixture.connection(id) && fixture.connection(id)->connected);
    const auto original = fixture.connection(id)->ref;

    auto record = [&](const std::string &session, ExtensionConnectionRef ref = {}) {
        PlaybackSessionEvent event;
        event.sessionId = session;
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Natural;
        event.atMs = nowEpochMs();
        event.trackPath = MediaRef{id, "fixture"}.toUri();
        event.connectionId = ref.id;
        event.connectionGeneration = ref.generation;
        fixture.host->recordSessionEvent(event);
    };

    auto group = [&](const std::string &reason) -> nj::Json {
        const auto exts = nj::getArrayOrEmpty(fixture.command("status", id), "extensions");
        if (exts.empty()) return nj::Json::object();
        const auto rows = nj::getArrayOrEmpty(exts.front(), "report_groups");
        for (const auto &row : rows) {
            if (nj::getString(row, "reason") == reason) return row;
        }
        return nj::Json::object();
    };

    auto manage = [&](const std::string &action, const nj::Json &selection, nj::Json extra = nj::Json::object()) {
        extra["action"] = action;
        extra["id"] = id;
        extra["target"] = nj::getValue(selection, "target");
        auto result = std::make_shared<std::optional<nj::Json>>();
        fixture.host->manageReports(extra, [result](nj::Json value) { *result = std::move(value); });
        return nt::waitFor([&] { return result->has_value(); }, 5000) && nj::getBool(**result, "ok");
    };

    record("bound", original);
    NT_TRY_COMPARE(fixture.fixtureLines(id, "receipts"), 1);
    NT_TRY_VERIFY(nj::getBool(group("pending"), "can_retry"));
    const auto selected = group("pending");
    record("single-connection-legacy");
    NT_TRY_COMPARE(fixture.fixtureLines(id, "receipts"), 2);
    NT_VERIFY(!manage("retry", selected, nj::Json{{"connection", "other"}}));
    NT_VERIFY(manage("retry", selected));
    NT_TRY_COMPARE(fixture.fixtureLines(id, "receipts"), 3);
    const auto beforeSwitch = selected;
    const auto replace = fixture.invoke(id, nj::Json{{"op", "replace"}});
    NT_TRY_VERIFY(!replace->values.empty() && fixture.connection(id) && fixture.connection(id)->ref.id != original.id);
    NT_VERIFY(!manage("retry", beforeSwitch));
    NT_VERIFY(!manage("discard", beforeSwitch, nj::Json{{"confirmed", true}}));
    NT_TRY_VERIFY(fixture.retained(id, 2) && !group("unbound").empty() && !group("retired").empty());
    NT_VERIFY(!manage("retry", group("unbound")));
    NT_VERIFY(!manage("retry", group("retired")));
    NT_VERIFY(!manage("discard", group("retired")));
    NT_VERIFY(manage("hide", group("unbound")));
    NT_TRY_COMPARE(nj::getInt(group("unbound"), "visible", -1), 0);
    NT_TRY_VERIFY(fixture.status(id).has_value() && fixture.status(id)->state == ExtensionStatus::State::Stopped);
    NT_TRY_VERIFY(!fixture.host->maintenanceTimerActiveForTest());
    NT_COMPARE(fixture.launches(id), 1);
    NT_COMPARE(fixture.fixtureLines(id, "receipts"), 3);
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.start());
    NT_COMPARE(nj::getInt(group("unbound"), "visible", -1), 0);
    NT_VERIFY(fixture.retained(id, 2));
    const auto stale = group("unbound");
    record("another");
    NT_TRY_COMPARE(nj::getInt(group("unbound"), "visible"), 1);
    NT_VERIFY(!manage("discard", stale, nj::Json{{"confirmed", true}}));
    NT_VERIFY(manage("discard", group("retired"), nj::Json{{"confirmed", true}}));
    NT_TRY_VERIFY(fixture.retained(id, 2) && group("retired").empty());
    NT_COMPARE(nj::getInt(group("unbound"), "count"), 2);
    NT_COMPARE(fixture.launches(id), 1);
    NT_COMPARE(fixture.fixtureLines(id, "receipts"), 3);

    // Replacement persists the helper's account. Reset only the stopped
    // helper to its first account, leaving the host pinned to the second.
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Stopped);
    }
    const auto connBefore = fixture.connection(id);
    NT_VERIFY(connBefore.has_value());
    const auto replacement = connBefore->ref;
    NT_VERIFY(replacement.id != original.id);
    const auto beforeWake = fixture.host->serviceRouting()->extension(id);
    NT_VERIFY(beforeWake && beforeWake->activeConnectionId == replacement.id);
    {
        std::error_code ec;
        NT_VERIFY(fs::remove(fixture.extensionState(id) / "account", ec) && !ec);
    }
    record("disconnected", replacement);
    NT_TRY_COMPARE(fixture.launches(id), 2);
    NT_TRY_VERIFY(fixture.status(id).has_value() && fixture.status(id)->state == ExtensionStatus::State::Stopped);
    NT_TRY_VERIFY(!fixture.host->maintenanceTimerActiveForTest());
    const auto afterWake = fixture.host->serviceRouting()->extension(id);
    NT_VERIFY(afterWake && afterWake->activeConnectionId.empty());
    NT_COMPARE(nj::getInt(group("disconnected"), "count"), 1);
    NT_VERIFY(!manage("retry", group("disconnected")));
    const auto connAfter = fixture.connection(id);
    NT_VERIFY(connAfter.has_value());
    NT_COMPARE(connAfter->ref.id, replacement.id);
    NT_COMPARE(connAfter->ref.generation, replacement.generation);
    NT_COMPARE(fixture.fixtureLines(id, "receipts"), 3);
    NT_VERIFY(fixture.accepted("remove-connection", id, replacement.toJson()));
    NT_TRY_VERIFY(!fixture.connection(id));
    NT_COMPARE(nj::getInt(group("retired"), "count"), 1);
    NT_VERIFY(!manage("retry", group("retired")));
    NT_COMPARE(fixture.launches(id), 2);
}

// The pipe can carry action 1 and helper request 1 concurrently. The native
// caller sees stale outcomes once, while account data stays with its owner.
    void directionalRequestsAndConnectionRetirement()
{
    Fixture fixture;
    const std::string id = "example.sessions";
    const std::string other = "example.other";
    const std::string connections = "connections";
    const std::string work = "work.status";
    NT_VERIFY(fixture.add(id, {}, nj::Json::array({connections, work}), true));
    NT_VERIFY(fixture.add(other, {}, nj::Json::array({connections, work}), true));
    NT_VERIFY(fixture.start());
    const nj::Json grants{{"grants", nj::Json::array({connections, work})}};
    NT_VERIFY(fixture.accepted("enable", id, grants));
    NT_VERIFY(fixture.accepted("enable", other, grants));
    const auto action = fixture.invoke(id);
    NT_VERIFY(nt::waitFor([&] { return action->values.size() == 1; }, 5000));
    NT_VERIFY(action->values.front().ok());
    NT_COMPARE(action->values.front().value->message, std::string("shared-id"));
    const auto conn0 = fixture.connection(id);
    NT_VERIFY(conn0.has_value());
    const auto first = conn0->ref;
    NT_VERIFY(conn0->connected);
    NT_VERIFY(!conn0->work.pending);
    {
        const auto exts = nj::getArrayOrEmpty(fixture.command("status", id), "extensions");
        NT_VERIFY(!exts.empty());
        const auto conns = nj::getArrayOrEmpty(exts.front(), "connections");
        NT_VERIFY(!conns.empty());
        const auto workObj = nj::getObjectOrEmpty(conns.front(), "work");
        NT_VERIFY(nj::getValue(workObj, "unknown").is_null());
    }

    const auto invoke = [&](const std::string &op, nj::Json input = nj::Json::object()) {
        input["op"] = op;
        return fixture.invoke(id, input);
    };
    const auto unknown = invoke("unknown-method");
    NT_VERIFY(nt::waitFor([&] { return unknown->values.size() == 1; }, 5000));
    NT_VERIFY(unknown->values.front().ok());
    NT_COMPARE(unknown->values.front().value->message, std::string("unknown_method"));

    NT_VERIFY(fixture.accepted("connect", other));
    NT_VERIFY(nt::waitFor([&] { return fixture.connection(other).has_value(); }, 5000));
    const auto foreign = invoke("foreign", nj::Json{{"foreign", fixture.connection(other)->ref.toJson()}});
    NT_VERIFY(nt::waitFor([&] { return foreign->values.size() == 1; }, 5000));
    NT_VERIFY(foreign->values.front().ok());
    NT_COMPARE(foreign->values.front().value->message, std::string("stale_connection"));
    NT_VERIFY(!fixture.connection(id)->work.pending);
    NT_VERIFY(!fixture.connection(other)->work.pending);

    const auto statusReply = invoke("readiness");
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return statusReply->values.size() == 1 && st && st->readiness.size() == 2;
    }, 5000));
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        const auto &readiness = st->readiness;
        NT_COMPARE(readiness.back().capability, work);
        NT_COMPARE(readiness.back().state, ExtensionReadiness::State::NeedsSignIn);
        NT_VERIFY(readiness.back().reason.empty());
        NT_COMPARE(st->state, ExtensionStatus::State::NeedsSignIn);
        NT_VERIFY(vecContains(st->granted, work));
    }

    fixture.session(id);
    const std::int64_t scheduled = nowEpochMs() + 60000;
    const auto owed = invoke("work", nj::Json{{"work", nj::Json{
        {"active", 0}, {"pending", 3}, {"unknown", 2}, {"next_wake_ms", scheduled}}}});
    NT_VERIFY(nt::waitFor([&] {
        const auto c = fixture.connection(id);
        return owed->values.size() == 1 && fixture.fixtureLines(id, "receipts") == 2
            && fixture.retained(id, 0) && c && c->work.unknown == 2;
    }, 5000));
    const auto wrong = invoke("wrong-scope");
    NT_VERIFY(nt::waitFor([&] { return wrong->values.size() == 1; }, 5000));
    NT_COMPARE(wrong->values.front().error.code, std::string("stale_connection"));

    const auto reopen = invoke("reopen");
    NT_VERIFY(nt::waitFor([&] {
        const auto c = fixture.connection(id);
        return reopen->values.size() == 1 && c && c->ref.generation == first.generation + 1;
    }, 5000));
    NT_COMPARE(reopen->values.front().error.code, std::string("stale_connection"));
    {
        const auto c = fixture.connection(id);
        NT_VERIFY(c.has_value());
        NT_COMPARE(c->ref.id, first.id);
    }
    const auto replace = invoke("replace");
    NT_VERIFY(nt::waitFor([&] {
        const auto c = fixture.connection(id);
        const auto st = fixture.status(id);
        return replace->values.size() == 1 && c && c->ref.id != first.id && st && st->readiness.size() == 2;
    }, 5000));
    NT_COMPARE(replace->values.front().error.code, std::string("stale_connection"));
    const auto replacement = fixture.connection(id)->ref;
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        const auto &rows = st->connections;
        NT_COMPARE(rows.size(), std::size_t{2});
        const auto original = std::find_if(rows.cbegin(), rows.cend(),
                                           [&first](const auto &row) { return row.ref.id == first.id; });
        NT_VERIFY(original != rows.cend());
        NT_VERIFY(original->retired);
        NT_COMPARE(original->work.pending, 3);
        NT_COMPARE(original->work.unknown, 2);
        NT_COMPARE(original->work.nextWakeMs, std::int64_t{0});
    }
    NT_VERIFY(!fixture.connection(id)->work.unknown);
    NT_VERIFY(!fixture.accepted("remove-connection", id, first.toJson()));
    NT_VERIFY(fixture.accepted("remove-connection", id, replacement.toJson()));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return !fixture.connection(id) && st && st->readiness.size() == 1
            && st->readiness.front().reason == "storage_unavailable";
    }, 5000));
    NT_COMPARE(fixture.launches(id), 1);
    NT_VERIFY(fixture.accepted("connect", id));
    NT_VERIFY(nt::waitFor([&] { return fixture.connection(id).has_value(); }, 5000));
    const auto newConn = fixture.connection(id);
    NT_VERIFY(newConn.has_value());
    NT_VERIFY(newConn->ref.id != replacement.id);
    NT_VERIFY(newConn->ref.id != first.id);
    NT_COMPARE(fixture.launches(id), 2);
}

// Host restart reloads a due wake even with no local delivery backlog. It
// waits while disabled, launches once on enable, and binds only the same account.
    void durableWakeRespectsDisableAndCurrentBinding()
{
    Fixture fixture;
    std::int64_t clock = nowEpochMs();
    fixture.timing.wakeClock = [&clock] { return clock; };
    const std::int64_t wake = clock + 60000;
    const std::string id = "example.sessions";
    const std::string idle = "example.idle";
    const nj::Json capabilities = nj::Json::array({"connections", "work.status"});
    NT_VERIFY(fixture.add(id, {}, capabilities, true));
    NT_VERIFY(fixture.add(idle, {}, capabilities, true));
    NT_VERIFY(fixture.start());
    const nj::Json grants{{"grants", capabilities}};
    NT_VERIFY(fixture.accepted("enable", id, grants));
    NT_VERIFY(fixture.accepted("enable", idle, grants));
    NT_VERIFY(fixture.accepted("connect", id));
    NT_VERIFY(nt::waitFor([&] { return fixture.connection(id).has_value(); }, 5000));
    const auto first = fixture.connection(id)->ref;
    const auto report = fixture.invoke(id, nj::Json{{"op", "work"}, {"work", nj::Json{
        {"active", 0}, {"pending", 2}, {"unknown", 2}, {"next_wake_ms", wake}}}});
    NT_VERIFY(nt::waitFor([&] {
        const auto c = fixture.connection(id);
        return report->values.size() == 1 && c && c->work.nextWakeMs == wake;
    }, 5000));
    NT_VERIFY(fixture.accepted("disable", id));
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.closeSettings());
    clock = wake + 1;
    NT_VERIFY(fixture.start());
    {
        const auto st = fixture.status(id);
        const auto c = fixture.connection(id);
        NT_VERIFY(st.has_value() && c.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Disabled);
        NT_VERIFY(!c->connected);
        NT_COMPARE(c->work.nextWakeMs, wake);
    }
    NT_COMPARE(fixture.launches(id), 1);
    NT_COMPARE(fixture.launches(idle), 0);
    NT_VERIFY(fixture.accepted("enable", id));
    NT_VERIFY(nt::waitFor([&] {
        const auto row = fixture.connection(id);
        return row && row->connected && row->work.nextWakeMs == 0;
    }, 5000));
    {
        const auto c = fixture.connection(id);
        NT_VERIFY(c.has_value());
        NT_COMPARE(c->ref.id, first.id);
        NT_COMPARE(c->ref.generation, first.generation + 1);
        NT_COMPARE(c->work.unknown, 2);
    }
    NT_COMPARE(fixture.launches(id), 2);
    NT_COMPARE(fixture.launches(idle), 0);
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.start());
    {
        const auto st = fixture.status(id);
        const auto c = fixture.connection(id);
        NT_VERIFY(st.has_value() && c.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Stopped);
        NT_COMPARE(c->work.unknown, 2);
        NT_COMPARE(c->work.nextWakeMs, std::int64_t{0});
    }
    NT_COMPARE(fixture.launches(id), 2);
}

// A qualified active count delays idle stop. Pending/unknown alone remains
// inspectable after the bounded lifetime and cannot hold the process open.
    void activeWorkHasABoundedIdleHold()
{
    Fixture fixture;
    fixture.timing.maintenanceMs = 10;
    fixture.timing.idleMs = 250;
    fixture.timing.activeWorkMs = 700;
    const std::string id = "example.sessions";
    const nj::Json capabilities = nj::Json::array({"connections", "work.status"});
    NT_VERIFY(fixture.add(id, {}, capabilities, true));
    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.accepted("enable", id, nj::Json{{"grants", capabilities}}));
    NT_VERIFY(fixture.accepted("connect", id));
    NT_VERIFY(nt::waitFor([&] { return fixture.connection(id).has_value(); }, 5000));
    const auto report = fixture.invoke(id, nj::Json{{"op", "work"}, {"work", nj::Json{
        {"active", 1}, {"pending", 2}, {"unknown", 1}}}});
    NT_VERIFY(nt::waitFor([&] {
        const auto c = fixture.connection(id);
        return report->values.size() == 1 && c && c->work.active == 1;
    }, 5000));
    const nj::Deadline acrossIdle(300);
    NT_VERIFY(nt::waitFor([&] { return acrossIdle.hasExpired(); }, 1000));
    {
        const auto c = fixture.connection(id);
        NT_VERIFY(c.has_value() && c->connected);
        NT_COMPARE(c->work.active, 1);
    }
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Stopped;
    }, 5000));
    const auto after = fixture.connection(id);
    NT_VERIFY(after && !after->connected);
    NT_COMPARE(after->work.active, 0);
    NT_COMPARE(after->work.pending, 2);
    NT_COMPARE(after->work.unknown, 1);
    NT_COMPARE(fixture.launches(id), 1);
}

    void catalogueRoutePreventsIdleStop()
{
    Fixture fixture;
    fixture.timing.maintenanceMs = 10;
    fixture.timing.idleMs = 250;
    const std::string id = "example.catalogue.idle";
    const fs::path exePath = fixture.executable(id);
    {
        static constexpr std::string_view script = R"PY(#!/usr/bin/python3
import json, sys

owner = sys.argv[1]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000,
             params={"account": "cat-account", "name": "Cat Account"})
    elif kind == "reply" and msg["id"] == 1:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        send("notify", name="status", data=dict(context, capability="catalogue", state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[], next=None))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY";
        NT_VERIFY(nt::writeFile(exePath, script));
        std::error_code ec;
        fs::permissions(exePath, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        NT_VERIFY(!ec);
    }
    {
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Catalogue Idle Fixture"},
            {"version", "1.0.0"},
            {"executable", exePath.string()},
            {"args", nj::Json::array({id})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "catalogue"})},
            {"destinations", nj::Json::array({nj::Json{{"id", "home"}, {"label", "Home"}}})},
        };
        NT_VERIFY(nt::writeFile(fixture.manifestPath(id), manifest.dump()));
    }

    NT_VERIFY(fixture.start());
    NT_VERIFY(fixture.accepted("enable", id));
    NT_VERIFY(fixture.accepted("connect", id));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Ready
            && std::ranges::any_of(st->readiness, [](const auto &r) {
                   return r.capability == ExtensionCatalogue::capability
                       && r.state == ExtensionReadiness::State::Ready;
               });
    }, 5000));

    const std::string routeId = nt::randomUuid();
    bool openedOk = false;
    bool invalidated = false;
    auto catConn = fixture.host->catalogueUpdated.connectScoped(
        [&](const ExtensionCatalogue::Update &update) {
            if (update.route != routeId) return;
            if (update.serial == 1 && update.reply.ok()) openedOk = true;
            if (update.serial == 0) invalidated = true;
        });
    fixture.host->openCatalogueRoute(routeId, 1, id, "home");
    NT_VERIFY(nt::waitFor([&] { return openedOk; }, 5000));
    NT_VERIFY(fixture.host->hasCatalogueRoute(routeId));

    // Wait well past idleMs: active catalogue route must keep the worker alive.
    const nj::Deadline acrossIdle(450);
    NT_VERIFY(nt::waitFor([&] { return acrossIdle.hasExpired(); }, 1500));
    {
        const auto st = fixture.status(id);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Ready);
    }
    NT_VERIFY(fixture.host->hasCatalogueRoute(routeId));
    NT_VERIFY(!invalidated);

    // Closing the route allows normal idle expiry to stop the worker.
    fixture.host->closeCatalogueRoute(routeId);
    NT_VERIFY(!fixture.host->hasCatalogueRoute(routeId));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Stopped;
    }, 5000));
}

    void manifestServicesAndServiceItemsValidation()
{
    Fixture fixture;
    const fs::path exe = fixture.executable("svc");
    NT_VERIFY(nt::copyFile(fixturePath(), exe));
    std::error_code ec;
    fs::permissions(exe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);

    auto writeAndRead = [&](const std::string &name, const nj::Json &extra) -> ExtensionManifest {
        nj::Json manifest{
            {"manifest_version", 1},
            {"id", name},
            {"name", "Service Test"},
            {"version", "1.0"},
            {"executable", exe.string()},
            {"args", nj::Json::array({"--id", name})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"media.resolve"})},
        };
        if (extra.is_object()) {
            for (const auto &[k, v] : extra.items()) manifest[k] = v;
        }
        const fs::path path = fixture.manifestPath(name);
        if (!nt::writeFile(path, manifest.dump())) return {};
        return ExtensionManifestReader::read(path.string(), {});
    };

    // Manifests omitting services and service_items keep working.
    const auto bare = writeAndRead("example.bare", nj::Json::object());
    NT_VERIFY2(bare.valid, bare.status.message);
    NT_VERIFY(bare.status.services.empty());
    NT_VERIFY(bare.status.serviceItems.empty());
    NT_VERIFY(bare.status.primaryService().empty());
    NT_VERIFY(!bare.status.playableServiceItem().has_value());
    NT_COMPARE(bare.status.streamingCapacity.maxPrefetchDepth, 1);
    NT_VERIFY(!bare.status.streamingCapacity.declared);

    const nj::Json capacity{
        {"peak_live_leases", 2},
        {"concurrent_reads", 2},
        {"min_speculative_resolve_interval_ms", 500},
        {"max_prefetch_depth", 1},
    };
    const auto capped = writeAndRead("example.capped", nj::Json{{"streaming_capacity", capacity}});
    NT_VERIFY2(capped.valid, capped.status.message);
    NT_VERIFY(capped.status.streamingCapacity.declared);
    NT_VERIFY(vecContains(capped.negotiatedFeatures, ExtensionProtocol::prefetch));
    NT_VERIFY(!vecContains(bare.negotiatedFeatures, ExtensionProtocol::prefetch));
    NT_COMPARE(capped.status.streamingCapacity.concurrentReads, 2);
    const auto cappedCapJson = nj::getObjectOrEmpty(extensionStatusJson(capped.status), "streaming_capacity");
    NT_COMPARE(nj::getInt(cappedCapJson, "min_speculative_resolve_interval_ms"), 500);
    nj::Json invalidCapacity = capacity;
    invalidCapacity["concurrent_reads"] = 0;
    NT_VERIFY(!writeAndRead("example.bad-capacity", nj::Json{{"streaming_capacity", invalidCapacity}}).valid);

    // Valid services + service_items, including default service and secondary key space.
    const nj::Json validItems{
        {"recording", nj::Json{{"service", "youtube"}, {"item", "video"}}},
        {"release", nj::Json{{"item", "album"}}},
        {"artist", nj::Json{{"service", "youtube"}, {"item", "channel"}}},
        {"playlist", nj::Json{{"item", "playlist"}}},
        {"genre", nj::Json{{"item", "genre"}}},
    };
    const auto valid = writeAndRead("org.muzaiten.ytm", nj::Json{
        {"requires_features", nj::Json::array({"stream-transport", "services"})},
        {"optional_features", nj::Json::array({"streaming-capacity", "prefetch"})},
        {"services", nj::Json::array({"youtube-music", "youtube"})},
        {"service_items", validItems},
    });
    NT_VERIFY2(valid.valid, valid.status.message);
    NT_COMPARE(valid.negotiatedFeatures,
               (std::vector<std::string>{"stream-transport", "services", "streaming-capacity", "prefetch"}));
    NT_COMPARE(valid.status.services, (std::vector<std::string>{"youtube-music", "youtube"}));
    NT_COMPARE(valid.status.primaryService(), std::string("youtube-music"));
    const auto recItem = valid.status.serviceItemFor("recording");
    NT_VERIFY(recItem.has_value());
    NT_COMPARE(recItem->service, std::string("youtube"));
    NT_COMPARE(recItem->item, std::string("video"));
    const auto relItem = valid.status.serviceItemFor("release");
    NT_VERIFY(relItem.has_value());
    NT_COMPARE(relItem->service, std::string("youtube-music"));
    NT_COMPARE(relItem->item, std::string("album"));
    const auto playable = valid.status.playableServiceItem();
    NT_VERIFY(playable.has_value());
    NT_COMPARE(playable->subjectKind, std::string("recording"));

    // Changing services or service_items changes the manifest fingerprint.
    const auto changedServices = writeAndRead("example.valid", nj::Json{
        {"services", nj::Json::array({"youtube-music"})},
    });
    NT_VERIFY(changedServices.valid);
    NT_VERIFY(changedServices.fingerprint != valid.fingerprint);
    const auto changedItem = writeAndRead("example.valid", nj::Json{
        {"services", nj::Json::array({"youtube-music", "youtube"})},
        {"service_items", nj::Json{
            {"recording", nj::Json{{"service", "youtube"}, {"item", "clip"}}},
        }},
    });
    NT_VERIFY(changedItem.valid);
    NT_VERIFY(changedItem.fingerprint != valid.fingerprint);

    // Declaring both recording and track is valid when playable: true disambiguates.
    const auto disambiguated = writeAndRead("example.dual", nj::Json{
        {"services", nj::Json::array({"qobuz"})},
        {"service_items", nj::Json{
            {"recording", nj::Json{{"item", "recording"}}},
            {"track", nj::Json{{"item", "track"}, {"playable", true}}},
        }},
    });
    NT_VERIFY2(disambiguated.valid, disambiguated.status.message);
    const auto disambPlayable = disambiguated.status.playableServiceItem();
    NT_VERIFY(disambPlayable.has_value());
    NT_COMPARE(disambPlayable->subjectKind, std::string("track"));

    // Malformed services and service_items are rejected with clear reasons.
    auto expectRejected = [&](const char *label, const nj::Json &extra) {
        const auto m = writeAndRead("example.bad", extra);
        NT_VERIFY2(!m.valid, label);
        NT_COMPARE(m.status.state, ExtensionStatus::State::Refused);
        NT_VERIFY2(!m.status.message.empty(), label);
    };

    expectRejected("services not an array", nj::Json{{"services", "youtube-music"}});
    expectRejected("services empty", nj::Json{{"services", nj::Json::array()}});
    {
        nj::Json tooMany = nj::Json::array();
        for (int i = 0; i < 17; ++i) tooMany.push_back("svc-" + std::to_string(i));
        expectRejected("services > 16", nj::Json{{"services", tooMany}});
    }
    expectRejected("services uppercase token", nj::Json{{"services", nj::Json::array({"YouTube"})}});
    expectRejected("services slash token", nj::Json{{"services", nj::Json::array({"youtube/video"})}});
    expectRejected("services consecutive dots", nj::Json{{"services", nj::Json::array({"a..b"})}});
    expectRejected("services duplicate token", nj::Json{{"services", nj::Json::array({"youtube", "youtube"})}});
    expectRejected("services non-string element", nj::Json{{"services", nj::Json::array({42})}});

    expectRejected("service_items without services", nj::Json{
        {"service_items", nj::Json{{"recording", nj::Json{{"item", "video"}}}}},
    });
    expectRejected("service_items not an object", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json::array()},
    });
    expectRejected("service_items invalid subject kind (album)", nj::Json{
        {"services", nj::Json::array({"youtube-music"})},
        {"service_items", nj::Json{{"album", nj::Json{{"item", "album"}}}}},
    });
    expectRejected("service_items invalid subject kind (listing)", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json{{"listing", nj::Json{{"item", "video"}}}}},
    });
    expectRejected("service_items non-object entry", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json{{"recording", "video"}}},
    });
    expectRejected("service_items unknown field", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json{{"recording", nj::Json{{"item", "video"}, {"unknown", true}}}}},
    });
    expectRejected("service_items missing item", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json{{"recording", nj::Json{{"service", "youtube"}}}}},
    });
    expectRejected("service_items invalid item token", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json{{"recording", nj::Json{{"item", "Bad_Item"}}}}},
    });
    expectRejected("service_items incompatible well-known item", nj::Json{
        {"services", nj::Json::array({"youtube-music"})},
        {"service_items", nj::Json{{"release", nj::Json{{"item", "artist"}}}}},
    });
    expectRejected("service_items undeclared service", nj::Json{
        {"services", nj::Json::array({"youtube-music"})},
        {"service_items", nj::Json{{"recording", nj::Json{{"service", "youtube"}, {"item", "video"}}}}},
    });
    expectRejected("service_items non-boolean playable", nj::Json{
        {"services", nj::Json::array({"youtube"})},
        {"service_items", nj::Json{{"recording", nj::Json{{"item", "video"}, {"playable", "yes"}}}}},
    });
    expectRejected("service_items playable on release", nj::Json{
        {"services", nj::Json::array({"youtube-music"})},
        {"service_items", nj::Json{{"release", nj::Json{{"item", "album"}, {"playable", true}}}}},
    });
    expectRejected("service_items both recording and track without playable", nj::Json{
        {"services", nj::Json::array({"qobuz"})},
        {"service_items", nj::Json{
            {"recording", nj::Json{{"item", "recording"}}},
            {"track", nj::Json{{"item", "track"}}},
        }},
    });
    expectRejected("service_items both recording and track marked playable", nj::Json{
        {"services", nj::Json::array({"qobuz"})},
        {"service_items", nj::Json{
            {"recording", nj::Json{{"item", "recording"}, {"playable", true}}},
            {"track", nj::Json{{"item", "track"}, {"playable", true}}},
        }},
    });
}

    void manifestSettingsValidation()
{
    // 1. Validate the shipped sample manifest directly.
    const fs::path samplePath = fs::path(fixturePath()).parent_path() / "extension_preferences_sample.extension.json";
    const auto sample = ExtensionManifestReader::read(samplePath.string(), {});
    NT_VERIFY2(sample.valid, sample.status.message);
    NT_COMPARE(sample.status.id, std::string("example.preferences"));
    NT_COMPARE(sample.status.settings.size(), std::size_t{4});
    NT_COMPARE(sample.status.settings[0].type, ExtensionSettingType::Bool);
    NT_COMPARE(sample.status.settings[1].type, ExtensionSettingType::Choice);
    NT_COMPARE(sample.status.settings[1].options.size(), std::size_t{3});
    NT_COMPARE(sample.status.settings[2].type, ExtensionSettingType::Int);
    NT_COMPARE(sample.status.settings[2].min, 10);
    NT_COMPARE(sample.status.settings[2].max, 200);
    NT_COMPARE(sample.status.settings[2].step, 10);
    NT_COMPARE(sample.status.settings[3].type, ExtensionSettingType::Text);
    NT_VERIFY(sample.status.settings[3].description.empty());
    NT_COMPARE(sample.status.settings[3].maxLength, 16);

    nt::TempDir dir("muzaiten-settings-val-");
    NT_VERIFY(dir.isValid());
    const fs::path exe = dir.filePath("dummy.sh");
    NT_VERIFY(nt::writeFile(exe, "#!/bin/sh\nexit 0\n"));
    std::error_code ec;
    fs::permissions(exe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);

    auto readWithSettings = [&](const std::optional<nj::Json> &settingsVal) -> ExtensionManifest {
        nj::Json obj{
            {"manifest_version", 1},
            {"id", "example.settings.test"},
            {"name", "Settings Test"},
            {"version", "1.0"},
            {"executable", exe.string()},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"actions"})},
        };
        if (settingsVal.has_value()) obj["settings"] = *settingsVal;
        const fs::path path = dir.filePath("example.settings.test.extension.json");
        if (!nt::writeFile(path, obj.dump())) return {};
        return ExtensionManifestReader::read(path.string(), {});
    };

    // 2. Boundary acceptance: 24 fields, 48-char key, 80-char label, 240-char description,
    //    24 choice options with 64-char id, 256 UTF-8 byte text.
    {
        nj::Json maxFields = nj::Json::array();
        nj::Json maxOptions = nj::Json::array();
        for (int i = 0; i < 24; ++i) {
            char prefix[16]{};
            std::snprintf(prefix, sizeof(prefix), "opt_%02d_", i);
            const std::string id = std::string(prefix) + std::string(57, 'a');
            NT_COMPARE(id.size(), std::size_t{64});
            maxOptions.push_back(nj::Json{{"id", id}, {"label", std::string(80, 'L')}});
        }
        const std::string maxKey(48, 'k');
        maxFields.push_back(nj::Json{
            {"key", maxKey},
            {"type", "choice"},
            {"label", std::string(80, 'X')},
            {"description", std::string(240, 'D')},
            {"default", nj::getString(maxOptions.front(), "id")},
            {"options", maxOptions},
        });
        // 85 * 3-byte UTF-8 chars (U+3042) + 1 ASCII char = 256 UTF-8 bytes exactly.
        const std::string utf8Max = repeatStr("\xE3\x81\x82", 85) + "z";
        NT_COMPARE(utf8Max.size(), std::size_t{256});
        maxFields.push_back(nj::Json{
            {"key", "utf8_text-1"},
            {"type", "text"},
            {"label", "UTF-8 Text"},
            {"default", utf8Max},
            {"max_length", 256},
        });
        for (int i = 2; i < 24; ++i) {
            maxFields.push_back(nj::Json{
                {"key", "flag_" + std::to_string(i)},
                {"type", "bool"},
                {"label", "Flag " + std::to_string(i)},
                {"default", false},
            });
        }
        const auto m = readWithSettings(maxFields);
        NT_VERIFY2(m.valid, m.status.message);
        NT_COMPARE(m.status.settings.size(), std::size_t{24});
    }

    // 3. Reject out-of-bounds, bad types, duplicates, unknown fields, and secrets.
    auto expectBad = [&](const char *label, const nj::Json &val) {
        const auto m = readWithSettings(val);
        NT_VERIFY2(!m.valid, label);
        NT_COMPARE(m.status.state, ExtensionStatus::State::Refused);
    };

    expectBad("settings not an array", nj::Json::object());
    {
        nj::Json over24 = nj::Json::array();
        for (int i = 0; i < 25; ++i) {
            over24.push_back(nj::Json{
                {"key", "k_" + std::to_string(i)},
                {"type", "bool"},
                {"label", "L"},
                {"default", false},
            });
        }
        expectBad("more than 24 settings", over24);
    }
    expectBad("duplicate key", nj::Json::array({
        nj::Json{{"key", "dup"}, {"type", "bool"}, {"label", "A"}, {"default", true}},
        nj::Json{{"key", "dup"}, {"type", "bool"}, {"label", "B"}, {"default", false}},
    }));
    expectBad("key empty", nj::Json::array({
        nj::Json{{"key", ""}, {"type", "bool"}, {"label", "A"}, {"default", true}},
    }));
    expectBad("key > 48", nj::Json::array({
        nj::Json{{"key", std::string(49, 'a')}, {"type", "bool"}, {"label", "A"}, {"default", true}},
    }));
    expectBad("key invalid char (dot)", nj::Json::array({
        nj::Json{{"key", "bad.key"}, {"type", "bool"}, {"label", "A"}, {"default", true}},
    }));
    expectBad("secret key password", nj::Json::array({
        nj::Json{{"key", "user_password"}, {"type", "text"}, {"label", "Password"}, {"default", ""}},
    }));
    expectBad("secret key api_key", nj::Json::array({
        nj::Json{{"key", "api_key"}, {"type", "text"}, {"label", "API Key"}, {"default", ""}},
    }));
    expectBad("secret key oauth_token", nj::Json::array({
        nj::Json{{"key", "oauth_token"}, {"type", "text"}, {"label", "Token"}, {"default", ""}},
    }));
    expectBad("unsupported type secret", nj::Json::array({
        nj::Json{{"key", "auth"}, {"type", "secret"}, {"label", "Auth"}, {"default", ""}},
    }));
    expectBad("unknown scope field", nj::Json::array({
        nj::Json{{"key", "flag"}, {"type", "bool"}, {"label", "Flag"}, {"default", true}, {"scope", "connection"}},
    }));
    expectBad("label > 80", nj::Json::array({
        nj::Json{{"key", "flag"}, {"type", "bool"}, {"label", std::string(81, 'a')}, {"default", true}},
    }));
    expectBad("label > 80 UTF-8 bytes", nj::Json::array({
        nj::Json{{"key", "flag"}, {"type", "bool"}, {"label", repeatStr("\xE7\x95\x8C", 27)}, {"default", true}},
    }));
    expectBad("description > 240", nj::Json::array({
        nj::Json{{"key", "flag"}, {"type", "bool"}, {"label", "Flag"}, {"description", std::string(241, 'd')}, {"default", true}},
    }));
    expectBad("bool non-bool default", nj::Json::array({
        nj::Json{{"key", "flag"}, {"type", "bool"}, {"label", "Flag"}, {"default", 1}},
    }));
    expectBad("choice empty options", nj::Json::array({
        nj::Json{{"key", "mode"}, {"type", "choice"}, {"label", "Mode"}, {"default", "a"}, {"options", nj::Json::array()}},
    }));
    {
        nj::Json over24Opts = nj::Json::array();
        for (int i = 0; i < 25; ++i) {
            over24Opts.push_back(nj::Json{{"id", "o" + std::to_string(i)}, {"label", "Option " + std::to_string(i)}});
        }
        expectBad("choice > 24 options", nj::Json::array({
            nj::Json{{"key", "mode"}, {"type", "choice"}, {"label", "Mode"}, {"default", "o0"}, {"options", over24Opts}},
        }));
    }
    expectBad("choice duplicate option id", nj::Json::array({
        nj::Json{{"key", "mode"}, {"type", "choice"}, {"label", "Mode"}, {"default", "a"},
                 {"options", nj::Json::array({
                     nj::Json{{"id", "a"}, {"label", "A"}},
                     nj::Json{{"id", "a"}, {"label", "A2"}},
                 })}},
    }));
    expectBad("choice option id > 64", nj::Json::array({
        nj::Json{{"key", "mode"}, {"type", "choice"}, {"label", "Mode"}, {"default", std::string(65, 'a')},
                 {"options", nj::Json::array({
                     nj::Json{{"id", std::string(65, 'a')}, {"label", "A"}},
                 })}},
    }));
    expectBad("choice default missing from options", nj::Json::array({
        nj::Json{{"key", "mode"}, {"type", "choice"}, {"label", "Mode"}, {"default", "missing"},
                 {"options", nj::Json::array({
                     nj::Json{{"id", "a"}, {"label", "A"}},
                 })}},
    }));
    expectBad("int missing bounds", nj::Json::array({
        nj::Json{{"key", "n"}, {"type", "int"}, {"label", "N"}, {"default", 5}},
    }));
    expectBad("int min > max", nj::Json::array({
        nj::Json{{"key", "n"}, {"type", "int"}, {"label", "N"}, {"default", 5}, {"min", 10}, {"max", 5}},
    }));
    expectBad("int float default", nj::Json::array({
        nj::Json{{"key", "n"}, {"type", "int"}, {"label", "N"}, {"default", 5.5}, {"min", 0}, {"max", 10}},
    }));
    expectBad("int unaligned step default", nj::Json::array({
        nj::Json{{"key", "n"}, {"type", "int"}, {"label", "N"}, {"default", 15}, {"min", 10}, {"max", 100}, {"step", 10}},
    }));
    expectBad("text max_length > 256", nj::Json::array({
        nj::Json{{"key", "t"}, {"type", "text"}, {"label", "T"}, {"default", ""}, {"max_length", 257}},
    }));
    expectBad("text default > 256 UTF-8 bytes", nj::Json::array({
        nj::Json{{"key", "t"}, {"type", "text"}, {"label", "T"}, {"default", repeatStr("\xE3\x81\x82", 86)}},
    }));
    expectBad("text multiline default", nj::Json::array({
        nj::Json{{"key", "t"}, {"type", "text"}, {"label", "T"}, {"default", "a\nb"}},
    }));
}

    void extensionSettingsPersistenceUpgradeAndRestart()
{
    Fixture fx;
    const fs::path prefsFixture = fs::path(fixturePath()).parent_path() / "extension_preferences_fixture.py";
    const fs::path samplePath = fs::path(fixturePath()).parent_path() / "extension_preferences_sample.extension.json";
    NT_VERIFY2(isExecutableFile(prefsFixture), prefsFixture.string());

    // Install declaring extension from the tested sample manifest.
    const std::string declId = "example.preferences";
    const fs::path declExe = fx.executable(declId);
    NT_VERIFY(nt::copyFile(prefsFixture, declExe));
    std::error_code ec;
    fs::permissions(declExe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);
    const auto sampleRaw = nt::readFile(samplePath);
    NT_VERIFY(sampleRaw.has_value());
    const auto sampleParsed = nj::parseJson(*sampleRaw);
    NT_VERIFY(sampleParsed.has_value() && sampleParsed->is_object());
    nj::Json sampleManifest = *sampleParsed;
    sampleManifest["executable"] = declExe.string();
    NT_VERIFY(nt::writeFile(fx.manifestPath(declId), sampleManifest.dump()));

    // Install undeclared extension using the same probe executable (no settings key in manifest).
    const std::string undeclId = "example.undeclared";
    const fs::path undeclExe = fx.executable(undeclId);
    NT_VERIFY(nt::copyFile(prefsFixture, undeclExe));
    fs::permissions(undeclExe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                    fs::perm_options::replace, ec);
    NT_VERIFY(!ec);
    {
        const nj::Json m{
            {"manifest_version", 1},
            {"id", undeclId},
            {"name", "Undeclared Sample"},
            {"version", "1.0"},
            {"executable", undeclExe.string()},
            {"args", nj::Json::array({"--id", undeclId, "--version", "1.0"})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"actions"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "inspect-settings"},
                {"label", "Inspect settings"},
                {"placement", "extensions-menu"},
                {"input", "none"},
            }})},
        };
        NT_VERIFY(nt::writeFile(fx.manifestPath(undeclId), m.dump()));
    }

    NT_VERIFY(fx.start());

    // 1. Offline inspection, edit, validation rejection, and reset while disabled (zero launches).
    {
        const auto st = fx.status(declId);
        NT_VERIFY(st.has_value());
        NT_COMPARE(st->state, ExtensionStatus::State::Disabled);
    }
    const auto initial = fx.host->extensionSettings(declId);
    NT_VERIFY(initial.ok);
    NT_COMPARE(initial.snapshot.extensionId, declId);
    NT_COMPARE(initial.snapshot.settings.size(), std::size_t{4});
    NT_COMPARE(initial.snapshot.restartRequired, false);
    NT_COMPARE(nj::getBool(initial.snapshot.values, "prefer_high_quality"), true);
    NT_COMPARE(nj::getString(initial.snapshot.values, "preferred_codec"), std::string("opus"));
    NT_COMPARE(nj::getInt(initial.snapshot.values, "catalogue_page_size"), 50);
    NT_COMPARE(nj::getString(initial.snapshot.values, "content_region"), std::string(""));
    NT_COMPARE(fx.launches(declId), 0);

    // Invalid updates are rejected atomically without mutating disk.
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"unknown_key", true}}).ok);
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"prefer_high_quality", "yes"}}).ok);
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"preferred_codec", "flac"}}).ok);
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"catalogue_page_size", 55}}).ok);
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"catalogue_page_size", 250}}).ok);
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"content_region", std::string(17, 'x')}}).ok);
    NT_VERIFY(!fx.host->setExtensionSettings(declId, nj::Json{{"content_region", "US\nJP"}}).ok);

    std::vector<std::string> changedEvents;
    auto settingsConn = fx.host->extensionSettingsChanged.connectScoped(
        [&](const std::string &id) { changedEvents.push_back(id); });

    const auto updated = fx.host->setExtensionSettings(declId, nj::Json{
        {"prefer_high_quality", false},
        {"preferred_codec", "aac"},
        {"catalogue_page_size", 120},
        {"content_region", "JP"},
    });
    NT_VERIFY2(updated.ok, updated.errorMessage);
    NT_COMPARE(updated.snapshot.restartRequired, false);
    NT_COMPARE(nj::getString(updated.snapshot.values, "preferred_codec"), std::string("aac"));
    NT_COMPARE(nj::getInt(updated.snapshot.values, "catalogue_page_size"), 120);
    NT_COMPARE(changedEvents, (std::vector<std::string>{declId}));
    NT_COMPARE(fx.launches(declId), 0);

    // Persisted in isolated host-owned per-extension JSON file, not in state.sqlite.
    const fs::path storeDir = fs::path(fx.paths.outboxPath).parent_path() / "extension-settings";
    const fs::path storeFile = ExtensionSettings::storeFilePath(storeDir.string(), declId);
    NT_VERIFY(nt::fileExists(storeFile));
    NT_VERIFY(fx.settings->setting("extensions/settings/" + declId).empty());

    // Offline reset while disabled clears overrides and returns defaults.
    const auto resetOffline = fx.host->resetExtensionSettings(declId);
    NT_VERIFY(resetOffline.ok);
    NT_COMPARE(resetOffline.snapshot.restartRequired, false);
    NT_COMPARE(nj::getString(resetOffline.snapshot.values, "preferred_codec"), std::string("opus"));
    NT_VERIFY(!nt::fileExists(storeFile));
    NT_COMPARE(fx.launches(declId), 0);

    // Set non-default values before first startup so helper receives them at session open.
    NT_VERIFY(fx.host->setExtensionSettings(declId, nj::Json{
        {"prefer_high_quality", false},
        {"preferred_codec", "aac"},
        {"catalogue_page_size", 100},
        {"content_region", "DE"},
    }).ok);

    // 2. Enable and invoke action: declaring helper gets settings in hello; undeclared does not.
    auto invokeInspect = [&](const std::string &extId) -> nj::Json {
        std::vector<Async::Result<ActionResult>> replies;
        fx.host->invokeAction(extId, "inspect-settings", nj::Json::object(), [&](Async::Result<ActionResult> r) {
            replies.push_back(std::move(r));
        });
        if (!nt::waitFor([&] { return !replies.empty(); }, 5000)) return nj::Json::object();
        if (!replies.front().ok()) return nj::Json::object();
        const auto parsed = nj::parseJson(replies.front().value->message);
        return (parsed && parsed->is_object()) ? *parsed : nj::Json::object();
    };

    NT_VERIFY(fx.accepted("enable", declId));
    NT_VERIFY(fx.accepted("enable", undeclId));

    const nj::Json firstObserved = invokeInspect(declId);
    NT_COMPARE(nj::getBool(firstObserved, "has_settings"), true);
    const auto firstSettings = nj::getObjectOrEmpty(firstObserved, "settings");
    NT_COMPARE(nj::getString(firstSettings, "preferred_codec"), std::string("aac"));
    NT_COMPARE(nj::getInt(firstSettings, "catalogue_page_size"), 100);
    NT_COMPARE(nj::getString(firstSettings, "content_region"), std::string("DE"));
    NT_COMPARE(fx.launches(declId), 1);

    const nj::Json undeclObserved = invokeInspect(undeclId);
    NT_COMPARE(nj::getBool(undeclObserved, "has_settings", true), false);
    NT_VERIFY(nj::getValue(undeclObserved, "settings").is_null());

    // 3. Running helper: edit sets restart_required=true without restarting helper; reverting clears it.
    NT_COMPARE(fx.host->extensionSettings(declId).snapshot.restartRequired, false);
    const auto liveEdit = fx.host->setExtensionSettings(declId, nj::Json{{"preferred_codec", "auto"}});
    NT_VERIFY(liveEdit.ok);
    NT_COMPARE(liveEdit.snapshot.restartRequired, true);
    NT_COMPARE(fx.launches(declId), 1);
    NT_COMPARE(fx.host->extensionSettings(declId).snapshot.restartRequired, true);

    // Active helper still holds original startup values (apply on next start).
    const nj::Json stillOld = invokeInspect(declId);
    NT_COMPARE(nj::getString(nj::getObjectOrEmpty(stillOld, "settings"), "preferred_codec"), std::string("aac"));
    NT_COMPARE(fx.launches(declId), 1);

    // Reverting to delivered value clears restart_required.
    const auto reverted = fx.host->setExtensionSettings(declId, nj::Json{{"preferred_codec", "aac"}});
    NT_VERIFY(reverted.ok);
    NT_COMPARE(reverted.snapshot.restartRequired, false);

    // Apply new edit, then restart helper (disable -> enable -> invoke) to verify next start delivers it.
    NT_VERIFY(fx.host->setExtensionSettings(declId, nj::Json{
        {"preferred_codec", "auto"},
        {"catalogue_page_size", 180},
    }).snapshot.restartRequired);
    NT_VERIFY(fx.accepted("disable", declId));
    NT_VERIFY(nt::waitFor([&] {
        const auto st = fx.status(declId);
        return st && st->state == ExtensionStatus::State::Disabled;
    }, 5000));
    NT_COMPARE(fx.host->extensionSettings(declId).snapshot.restartRequired, false);
    NT_VERIFY(fx.accepted("enable", declId));
    const nj::Json secondObserved = invokeInspect(declId);
    NT_COMPARE(fx.launches(declId), 2);
    const auto secondSettings = nj::getObjectOrEmpty(secondObserved, "settings");
    NT_COMPARE(nj::getString(secondSettings, "preferred_codec"), std::string("auto"));
    NT_COMPARE(nj::getInt(secondSettings, "catalogue_page_size"), 180);
    NT_COMPARE(fx.host->extensionSettings(declId).snapshot.restartRequired, false);

    // 4. Safe upgrade defaults: remove "auto" choice, narrow int max to 100, add a new field, drop content_region.
    nj::Json upgradedManifest = sampleManifest;
    upgradedManifest["version"] = "2.0";
    upgradedManifest["args"] = nj::Json::array({"--id", declId, "--version", "2.0"});
    upgradedManifest["settings"] = nj::Json::array({
        nj::Json{
            {"key", "prefer_high_quality"},
            {"type", "bool"},
            {"label", "Prefer higher stream quality"},
            {"default", true},
        },
        nj::Json{
            {"key", "preferred_codec"},
            {"type", "choice"},
            {"label", "Preferred audio codec"},
            {"default", "opus"},
            {"options", nj::Json::array({
                nj::Json{{"id", "opus"}, {"label", "Opus"}},
            })},
        },
        nj::Json{
            {"key", "catalogue_page_size"},
            {"type", "int"},
            {"label", "Catalogue page size"},
            {"default", 40},
            {"min", 10},
            {"max", 100},
            {"step", 10},
        },
        nj::Json{
            {"key", "enable_prefetch_hints"},
            {"type", "bool"},
            {"label", "Enable prefetch hints"},
            {"default", true},
        },
    });
    NT_VERIFY(nt::writeFile(fx.manifestPath(declId), upgradedManifest.dump()));
    NT_VERIFY(fx.update(declId));

    const auto afterUpgrade = fx.host->extensionSettings(declId);
    NT_VERIFY(afterUpgrade.ok);
    // Still-valid override survives upgrade:
    NT_COMPARE(nj::getBool(afterUpgrade.snapshot.values, "prefer_high_quality"), false);
    // Removed choice ("auto") and out-of-range int (180 > 100) safely fall back to v2 defaults:
    NT_COMPARE(nj::getString(afterUpgrade.snapshot.values, "preferred_codec"), std::string("opus"));
    NT_COMPARE(nj::getInt(afterUpgrade.snapshot.values, "catalogue_page_size"), 40);
    // Newly added field gets its v2 default; removed field is omitted:
    NT_COMPARE(nj::getBool(afterUpgrade.snapshot.values, "enable_prefetch_hints"), true);
    NT_VERIFY(!afterUpgrade.snapshot.values.contains("content_region"));

    const nj::Json upgradedObserved = invokeInspect(declId);
    NT_COMPARE(nj::getObjectOrEmpty(upgradedObserved, "settings"), afterUpgrade.snapshot.values);

    // 5. Corrupt persisted file falls back safely to defaults and can be reset cleanly.
    NT_VERIFY(nt::writeFile(storeFile, "{corrupt-json"));
    const auto recovered = fx.host->extensionSettings(declId);
    NT_VERIFY(recovered.ok);
    NT_COMPARE(nj::getBool(recovered.snapshot.values, "prefer_high_quality"), true);
    NT_VERIFY(fx.host->resetExtensionSettings(declId).ok);
    NT_VERIFY(!nt::fileExists(storeFile));
}

    void replaceProcessDuringIdleStoppingDrainsIdleMediaRequests()
{
    Fixture fx;
    NT_VERIFY(fx.directory.isValid());
    fx.timing.maintenanceMs = 20;
    fx.timing.idleMs = 150;
    const std::string id = "example.idlereplace";
    NT_VERIFY(fx.add(id, {}, nj::Json::array({"work.status"})));
    NT_VERIFY(fx.start());
    NT_VERIFY(fx.host->setEnabled(id, true));

    Track track;
    track.path = MediaRef{id, "song-1"}.toUri();
    track.title = "Song 1";

    // Start the helper via an initial media.resolve so it becomes Ready.
    std::optional<Async::Result<PlayableSource>> initial;
    fx.host->resolver().resolve(track, ResolvePurpose::Play, [&](auto r) { initial = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return initial.has_value(); }, 5000));
    NT_VERIFY2(initial->ok(), initial->error.code);

    auto *proc = fx.host->processForTest(id);
    NT_VERIFY(proc != nullptr);
    NT_VERIFY2(nt::waitFor([&] { return proc->stopping(); }, 3000),
               "Expected helper to enter idleStopping window");

    // Queue media.resolve during idleStopping, then immediately trigger replaceProcess().
    std::optional<Async::Result<PlayableSource>> queuedDuringIdleStop;
    fx.host->resolver().resolve(track, ResolvePurpose::Play, [&](auto r) { queuedDuringIdleStop = std::move(r); });
    NT_VERIFY2(fx.host->setEnabled(id, true, false, {"work.status"}), fx.host->lastError());

    NT_VERIFY(nt::waitFor([&] { return queuedDuringIdleStop.has_value(); }, 5000));
    NT_COMPARE(queuedDuringIdleStop->status, Async::Status::Failed);
    NT_COMPARE(queuedDuringIdleStop->error.code, std::string("extension_unavailable"));

    // Subsequent media.resolve must NOT deadlock in idleStopping.
    std::optional<Async::Result<PlayableSource>> afterReplace;
    fx.host->resolver().resolve(track, ResolvePurpose::Play, [&](auto r) { afterReplace = std::move(r); });
    NT_VERIFY(nt::waitFor([&] { return afterReplace.has_value(); }, 5000));
    NT_VERIFY2(afterReplace->ok(), afterReplace->error.code);
}

    void fingerprintIncludesScriptArgsAndCacheInvalidatesOnChange()
{
    nt::TempDir dir("muzaiten-fp-args-");
    NT_VERIFY(dir.isValid());
    const fs::path scriptPath = dir.filePath("helper.py");
    const fs::path manifestPath = dir.filePath("example.script.extension.json");

    NT_VERIFY(nt::writeFile(scriptPath, "print('v1')\n"));
    const nj::Json manifestObj{
        {"manifest_version", 1},
        {"id", "example.script"},
        {"name", "Script Fixture"},
        {"version", "1.0"},
        {"executable", "/usr/bin/python3"},
        {"args", nj::Json::array({"-u", "helper.py"})},
        {"protocol_versions", nj::Json::array({1})},
        {"capabilities", nj::Json::array({"actions"})},
    };
    NT_VERIFY(nt::writeFile(manifestPath, manifestObj.dump()));

#if defined(__unix__) || defined(__APPLE__)
    // Backdate script mtime by 10 seconds to exercise the steady-state SHA-256 cache hit path.
    struct utimbuf past{std::time(nullptr) - 10, std::time(nullptr) - 10};
    ::utime(scriptPath.c_str(), &past);
#endif

    const auto firstRead = ExtensionManifestReader::read(manifestPath.string(), {});
    NT_VERIFY2(firstRead.valid, firstRead.status.message);
    const auto secondRead = ExtensionManifestReader::read(manifestPath.string(), {});
    NT_VERIFY(secondRead.valid);
    NT_COMPARE(secondRead.fingerprint, firstRead.fingerprint);

    // Same-length in-place modification immediately invalidates cached fingerprint.
    NT_VERIFY(nt::writeFile(scriptPath, "print('v2')\n"));
    const auto thirdRead = ExtensionManifestReader::read(manifestPath.string(), {});
    NT_VERIFY(thirdRead.valid);
    NT_VERIFY(thirdRead.fingerprint != firstRead.fingerprint);

    // Immediate second same-length write (within coarse timer tick) also invalidates.
    NT_VERIFY(nt::writeFile(scriptPath, "print('v3')\n"));
    const auto fourthRead = ExtensionManifestReader::read(manifestPath.string(), {});
    NT_VERIFY(fourthRead.valid);
    NT_VERIFY(fourthRead.fingerprint != thirdRead.fingerprint);
}

    void fingerprintIncludesCodeNamedByOptions()
{
    nt::TempDir dir("muzaiten-fp-options-");
    NT_VERIFY(dir.isValid());
    const fs::path manifest = dir.filePath("example.script.extension.json");
    const std::string elf("\x7f" "ELF\x02", 5);
    struct Case { std::vector<std::string> args; std::string file, content; };
    const std::vector<Case> cases{
        {{"--quiet", "helper.py"}, "helper.py", "print('v1')\n"},
        {{"--script=helper.py"}, "helper.py", "print('v1')\n"},
        {{"--", "helper.py"}, "helper.py", "print('v1')\n"},
        {{"--script", dir.filePath("helper.py").string()}, "helper.py", "print('v1')\n"},
        {{"--script", "helper"}, "helper", "#!/bin/sh\n"},
        {{"--tool", "tool"}, "tool", elf},
    };
    for (const auto &item : cases) {
        const fs::path file = dir.filePath(item.file);
        const auto &shape = item.args.front();
        NT_VERIFY(nt::writeFile(file, item.content));
        NT_VERIFY(writeArgumentManifest(manifest, "example.script", "/bin/sh", item.args));
        const auto before = ExtensionManifestReader::read(manifest.string(), {});
        NT_VERIFY2(before.valid, before.status.message);
        NT_VERIFY(appendToFile(file, "changed\n"));
        const auto after = ExtensionManifestReader::read(manifest.string(), {});
        NT_VERIFY2(after.valid, after.status.message);
        NT_VERIFY2(after.fingerprint != before.fingerprint, shape);
    }
}

    void fingerprintIsStableForOtherArguments()
{
    nt::TempDir dir("muzaiten-fp-stable-");
    NT_VERIFY(dir.isValid());
    const fs::path manifest = dir.filePath("example.script.extension.json");
    const fs::path script = dir.filePath("helper.py");
    const fs::path log = dir.filePath("run.log");
    NT_VERIFY(nt::writeFile(script, "print('v1')\n"));
    struct Case { std::vector<std::string> args; std::vector<ArgumentFile> covered; };
    const std::vector<Case> cases{
        {{}, {}},
        {{"--id", "example.script"}, {}},
        {{"--log", "run.log"}, {}},
        {{"--log=run.log"}, {}},
        {{"--log", log.string()}, {}},
        {{"-l", "plain.log"}, {}},
        {{"helper.py", "--log", "run.log"}, {{0, script}}},
        {{"-u", "helper.py"}, {{1, script}}},
        {{"--level=2", "helper.py"}, {{1, script}}},
    };
    const fs::path plainLog = dir.filePath("plain.log");
    std::error_code ec;
    for (const auto permissions : {fs::perms{0600}, fs::perms{0700}}) {
        for (const auto &item : cases) {
            const std::string shape = nj::Json(item.args).dump();
            NT_VERIFY(nt::writeFile(log, "one\n") && nt::writeFile(plainLog, "one\n"));
            fs::permissions(log, permissions, ec);
            NT_VERIFY(!ec);
            NT_VERIFY(writeArgumentManifest(manifest, "example.script", "/bin/sh", item.args));
            const auto expected = approvalFingerprint(manifest, "/bin/sh", item.covered);
            const auto before = ExtensionManifestReader::read(manifest.string(), {});
            NT_VERIFY2(before.valid, before.status.message);
            NT_VERIFY2(before.fingerprint == expected, shape);
            NT_VERIFY(appendToFile(log, "two\n") && appendToFile(plainLog, "two\n"));
            NT_VERIFY2(ExtensionManifestReader::read(manifest.string(), {}).fingerprint == expected, shape);
        }
    }
}

    void fingerprintHashesALinkedScriptOnce()
{
    nt::TempDir dir("muzaiten-fp-link-");
    NT_VERIFY(dir.isValid());
    const std::string id = "example.script";
    const std::string dataRoot = dir.filePath("data").string();
    const fs::path manifest = dir.filePath(id + ".extension.json");
    const fs::path script = dir.filePath("helper.py");
    const fs::path link = fs::path(dataRoot) / id / "helper.py";
    std::error_code ec;
    fs::create_directories(link.parent_path(), ec);
    NT_VERIFY(!ec);
    NT_VERIFY(nt::writeFile(script, "print('v1')\n"));
    NT_VERIFY(writeArgumentManifest(manifest, id, "/bin/sh", {"-u", "helper.py"}));
    const auto expected = approvalFingerprint(manifest, "/bin/sh", {{1, script}});
    NT_COMPARE(ExtensionManifestReader::read(manifest.string(), dataRoot).fingerprint, expected);
    fs::create_symlink(script, link, ec);
    NT_VERIFY(!ec);
    NT_COMPARE(ExtensionManifestReader::read(manifest.string(), dataRoot).fingerprint, expected);
    NT_VERIFY(appendToFile(script, "changed\n"));
    NT_VERIFY(ExtensionManifestReader::read(manifest.string(), dataRoot).fingerprint != expected);
    NT_VERIFY(nt::writeFile(script, "print('v1')\n"));
    NT_VERIFY(fs::remove(link, ec) && !ec);
    NT_COMPARE(ExtensionManifestReader::read(manifest.string(), dataRoot).fingerprint, expected);
}

// Claim: a script behind an option is pinned at the path launch opens, including a relative
// name in the working directory, while a data file behind an option can change freely.
    void changedOptionScriptRequiresApprovalBeforeLaunch()
{
    for (const bool relative : {false, true}) {
        Fixture fixture;
        NT_VERIFY(fixture.directory.isValid());
        const std::string id = "example.option";
        const fs::path data = fs::path(fixture.paths.dataRoot) / id;
        const fs::path script = relative ? data / "helper.sh" : fixture.directory.filePath("bin/helper.sh");
        std::error_code ec;
        fs::create_directories(data, ec);
        NT_VERIFY(!ec);
        NT_VERIFY(nt::writeFile(script, "echo launched >> \"$MUZAITEN_EXTENSION_STATE_DIR/launches\"\n"
                                         "exec '" + fixturePath() + "' --id " + id + "\n"));
        NT_VERIFY(nt::writeFile(data / "run.log", "one\n"));
        NT_VERIFY(writeArgumentManifest(fixture.manifestPath(id), id, "/bin/bash",
            {"--norc", relative ? std::string("helper.sh") : script.string(), "--log", "run.log"}));
        NT_VERIFY(fixture.start());
        NT_VERIFY(fixture.host->setEnabled(id, true));
        const auto approved = fixture.invoke(id);
        NT_VERIFY(nt::waitFor([&] { return approved->values.size() == 1; }, 5000));
        NT_VERIFY2(approved->values.front().ok(), approved->values.front().error.code);
        NT_COMPARE(fixture.launches(id), 1);
        NT_VERIFY(fixture.close());

        NT_VERIFY(appendToFile(data / "run.log", "two\n"));
        NT_VERIFY(fixture.start());
        NT_COMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);

        NT_VERIFY(nt::writeFile(script, "# changed\n" + nt::readFile(script).value_or(std::string{})));
        const auto refused = fixture.invoke(id);
        NT_VERIFY(nt::waitFor([&] { return refused->values.size() == 1; }, 5000));
        NT_VERIFY2(!refused->values.front().ok(), relative ? "relative" : "absolute");
        NT_COMPARE(fixture.status(id)->state, ExtensionStatus::State::NeedsApproval);
        NT_COMPARE(fixture.launches(id), 1);
        NT_VERIFY(fixture.update(id));
        const auto reapproved = fixture.invoke(id);
        NT_VERIFY(nt::waitFor([&] { return reapproved->values.size() == 1; }, 5000));
        NT_VERIFY2(reapproved->values.front().ok(), reapproved->values.front().error.code);
        NT_COMPARE(fixture.launches(id), 2);
    }
}

    void storedApprovalsAskOnlyForNewlyCoveredScripts()
{
    Fixture fixture;
    NT_VERIFY(fixture.directory.isValid());
    const fs::path script = fixture.directory.filePath("bin/helper.py");
    const fs::path log = fixture.directory.filePath("run.log");
    NT_VERIFY(nt::writeFile(script, "print('v1')\n"));
    NT_VERIFY(nt::writeFile(log, "one\n"));
    fixture.settings = std::make_unique<SettingsStore>(fixture.directory.filePath("settings.sqlite").string());
    NT_VERIFY(fixture.settings->isOpen());
    struct Case { std::string id; std::vector<std::string> args; std::vector<ArgumentFile> covered; };
    const std::string affected = "example.affected";
    const std::vector<Case> cases{
        {"example.plain", {script.string()}, {{0, script}}},
        {"example.data", {"--log", log.string()}, {}},
        {affected, {"--quiet", script.string()}, {}},
    };
    for (const auto &item : cases) {
        const fs::path manifest = fixture.manifestPath(item.id);
        NT_VERIFY(writeArgumentManifest(manifest, item.id, "/bin/sh", item.args));
        NT_VERIFY(fixture.settings->setSetting("extensions/approval/" + item.id,
                                               approvalFingerprint(manifest, "/bin/sh", item.covered)));
    }
    NT_VERIFY(fixture.start());
    NT_COMPARE(fixture.status("example.plain")->state, ExtensionStatus::State::Stopped);
    NT_COMPARE(fixture.status("example.data")->state, ExtensionStatus::State::Stopped);
    NT_COMPARE(fixture.status(affected)->state, ExtensionStatus::State::NeedsApproval);
    NT_VERIFY(fixture.update(affected));
    NT_VERIFY(fixture.close());
    NT_VERIFY(fixture.start());
    for (const auto &item : cases)
        NT_COMPARE(fixture.status(item.id)->state, ExtensionStatus::State::Stopped);
}

    void artworkPinRootAllowsSymlinkedAncestorAndRejectsSymlinkLeaf()
{
#if !defined(__unix__) && !defined(__APPLE__)
    NT_SKIP("Symlink pinRoot test requires POSIX");
#else
    nt::TempDir dir("muzaiten-pinroot-");
    NT_VERIFY(dir.isValid());
    const fs::path realBase = dir.filePath("real");
    const fs::path realCache = realBase / "ext-cache";
    std::error_code ec;
    NT_VERIFY(fs::create_directories(realCache, ec) && !ec);

    const fs::path symBase = dir.filePath("sym-home");
    fs::create_symlink(realBase, symBase, ec);
    NT_VERIFY(!ec);
    const fs::path throughSymlinkAncestor = symBase / "ext-cache";

    const ExtensionArtwork::Permit permit;
    const auto root = ExtensionArtwork::pinRoot(throughSymlinkAncestor.string(), permit);
    NT_VERIFY2(root != nullptr, "pinRoot must succeed when an ancestor directory is a symlink");
    NT_VERIFY(ExtensionArtwork::rootMatchesPath(*root, throughSymlinkAncestor.string()));
    NT_VERIFY(ExtensionArtwork::rootMatchesPath(*root, realCache.string()));

    // A symlink at the cache directory leaf itself must still be rejected.
    const fs::path symLeaf = dir.filePath("leaf-link");
    fs::create_symlink(realCache, symLeaf, ec);
    NT_VERIFY(!ec);
    NT_VERIFY(ExtensionArtwork::pinRoot(symLeaf.string(), permit) == nullptr);
#endif
}

    void secretsWipeAndPassphraseAreCowSafeAndGuardDeleteIfEqual()
{
    // 1. Owned std::string is zeroed in place.
    std::string ownedBytes("secret-value-1234", 17);
    NT_VERIFY(ownedBytes[0] == 's');
    ExtensionSecrets::wipe(ownedBytes);
    NT_VERIFY(ownedBytes.empty());

    // 2. Copying a std::string creates an independent buffer; wiping one does not touch the other.
    std::string original("shared-token-9876", 17);
    std::string copy = original;
    ExtensionSecrets::wipe(copy);
    NT_VERIFY(copy.empty());
    NT_COMPARE(original, std::string("shared-token-9876"));
    ExtensionSecrets::wipe(original);
    NT_VERIFY(original.empty());

    // 3. Passphrase stores bytes in locked Sensitive storage and wipes owned std::string cleanly.
    std::string ownedPass("vault-pass-42");
    const auto value = ExtensionSecrets::passphrase(std::move(ownedPass));
    NT_VERIFY(value != nullptr);
    NT_COMPARE(value->bytes, std::string("vault-pass-42"));

    // 4. DeleteIfEqual on SessionMemory returns Unsupported instead of crashing.
    nt::TempDir dir("muzaiten-secrets-wipe-");
    NT_VERIFY(dir.isValid());
    const std::string dirStd = dir.pathString();
    ExtensionSecrets secrets({dirStd}, dirStd, ExtensionSecretBackend::SessionMemory);
    std::optional<ExtensionSecrets::Result> observed;
    secrets.request("example.ext", "fp", "conn",
                    "slot", ExtensionSecrets::Operation::DeleteIfEqual,
                    "val", nj::Deadline(1000), [] { return true; },
                    [&](ExtensionSecrets::Result r, std::string_view) { observed = r; });
    NT_VERIFY(observed.has_value());
    NT_COMPARE(*observed, ExtensionSecrets::Result::Unsupported);
}

};

NT_MAIN(ExtensionHostTest)
