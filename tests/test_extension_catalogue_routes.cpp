#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionCatalogue.h"
#include "extensions/ExtensionHost.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;
using namespace ExtensionCatalogue;

constexpr std::string_view extensionId = "example.catalogue.routes";

// Search text and detail keys that start with "fail" get a retryable error.
constexpr std::string_view helperScript = R"PY(#!/usr/bin/env python3
import json, sys

owner = sys.argv[1]
context = {}

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

def track(key, title):
    ref = {"service": "synthetic", "item": "recording", "key": key}
    return {"ref": ref, "subject_kind": "recording",
            "listing": dict(ref, playable=True), "fields": {"title": title}}

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000,
             params={"account": "route-account", "name": "Route Account"})
    elif kind == "reply" and msg["id"] == 1:
        data = msg["result"]
        context = {"connection": data["connection"], "generation": data["generation"]}
        for capability in ("catalogue", "media.resolve"):
            send("notify", name="status", data=dict(context, capability=capability, state="ready"))
    elif kind == "request":
        rid, method, params = msg["id"], msg["method"], msg.get("params", {})
        if method == "shutdown":
            send("reply", id=rid, result={})
            break
        wanted = params.get("query", "") if method == "catalogue.search" else params.get("ref", {}).get("key", "")
        if wanted.startswith("fail"):
            send("reply", id=rid, error=dict(context, code="upstream_unavailable"))
        elif method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[track("home-1", "Home One")], next=None))
        elif method == "catalogue.search":
            send("reply", id=rid, result=dict(context, items=[track("found-1", "Found One")], next=None))
        elif method == "catalogue.detail":
            ref = params["ref"]
            send("reply", id=rid, result=dict(context,
                 item={"ref": ref, "subject_kind": "playlist", "fields": {"title": "Synthetic List"}},
                 items=[track("child-1", "Child One")]))
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY";

class HostFixture {
public:
    nt::TempDir dir{"muzaiten-catalogue-routes-"};
    ExtensionHost::Paths paths;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.manifestDirs = {dir.filePath("manifests").string()};
        paths.dataRoot = dir.filePath("data").string();
        paths.stateRoot = dir.filePath("state").string();
        paths.cacheRoot = dir.filePath("cache").string();
        paths.outboxPath = dir.filePath("extensions.sqlite").string();
        std::error_code ec;
        fs::create_directories(paths.manifestDirs.front(), ec);
        fs::create_directories(dir.filePath("bin"), ec);
    }

    ~HostFixture()
    {
        if (host) {
            bool done = false;
            host->shutdown(std::chrono::milliseconds(2000), [&](bool) { done = true; });
            [[maybe_unused]] const bool ok = nt::waitFor([&] { return done; }, 3000);
            host.reset();
        }
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            bool flushed = false;
            mirror->flush({}, [&](bool) { flushed = true; });
            [[maybe_unused]] const bool okFlush = nt::waitFor([&] { return flushed; }, 5000);
            bool stopped = false;
            auto stopConn = mirror->stopped.connectScoped([&] { stopped = true; });
            mirror->stop();
            [[maybe_unused]] const bool okStop = nt::waitFor([&] { return stopped; }, 5000);
        }
        settings.reset();
    }

    bool start()
    {
        const std::string id{extensionId};
        const fs::path exe = dir.filePath("bin/helper.py");
        if (!nt::writeFile(exe, helperScript)) return false;
        std::error_code ec;
        fs::permissions(exe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Catalogue Routes Fixture"},
            {"version", "1.0.0"},
            {"executable", exe.string()},
            {"args", nj::Json::array({id})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "catalogue", "media.resolve"})},
            {"destinations", nj::Json::array({nj::Json{{"id", "home"}, {"label", "Home"}}})},
        };
        if (!nt::writeFile(fs::path(paths.manifestDirs.front()) / (id + ".extension.json"), manifest.dump()))
            return false;
        settings = std::make_unique<SettingsStore>(dir.filePath("settings.sqlite").string());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings);
        const auto accepted = [&](const std::string &command) {
            return nj::getBool(host->handleIpc(command, nj::Json{{"id", id}}), "ok");
        };
        if (!nt::waitFor([&] {
                return nj::getBool(host->handleIpc("extensions-status", nj::Json::object()), "storage_ready");
            }, 5000)
            || !accepted("extensions-enable") || !accepted("extensions-connect"))
            return false;
        return nt::waitFor([&] {
            const auto rows = host->extensions();
            const auto row = std::ranges::find(rows, id, &ExtensionStatus::id);
            return row != rows.end() && row->state == ExtensionStatus::State::Ready
                && std::ranges::any_of(row->readiness, [](const auto &ready) {
                       return ready.capability == ExtensionCatalogue::capability
                           && ready.state == ExtensionReadiness::State::Ready;
                   });
        }, 5000);
    }
};

struct RouteClient {
    ExtensionHost &host;
    std::string route = nt::randomUuid();
    std::vector<Update> updates;
    nj::ScopedConnection connection;

    explicit RouteClient(ExtensionHost &owner)
        : host(owner)
        , connection(owner.catalogueUpdated.connectScoped([this](const Update &update) {
            if (update.route == route) updates.push_back(update);
        }))
    {
    }

    const Update *await(std::uint64_t serial)
    {
        const auto find = [&] { return std::ranges::find(updates, serial, &Update::serial); };
        return nt::waitFor([&] { return find() != updates.end(); }, 5000) ? &*find() : nullptr;
    }

    // The desktop sends the serial and the rows of the view it is showing.
    bool rowUsable(const Update &shown, bool detail)
    {
        const auto &result = *shown.reply.value;
        const auto &item = detail ? result.detailItems.front() : std::get<Page>(result.content).items.front();
        DirectActionSelection selection;
        selection.route = route;
        selection.serial = shown.serial;
        selection.detail = detail;
        selection.session = result.session;
        selection.items = {DirectActionItem::fromItem(item, 0)};
        selection.action = "play_now";
        return host.resolveDirectCatalogueItems(selection).has_value();
    }
};

Detail playlist(const std::string &key)
{
    return Detail{{"synthetic", "playlist", key}, SubjectKind::Playlist};
}

} // namespace

class ExtensionCatalogueRoutesTest final {
public:
    NT_SUITE(ExtensionCatalogueRoutesTest)
    NT_CASE(failedDetailKeepsThePageUsable)
    NT_CASE(failedPageKeepsThePreviousPageUsable)
    NT_CASE(successfulReplyReplacesTheView)
    NT_END_SUITE()

    void failedDetailKeepsThePageUsable()
    {
        HostFixture fx;
        NT_VERIFY(fx.start());
        RouteClient client(*fx.host);
        fx.host->openCatalogueRoute(client.route, 1, std::string(extensionId), "home");
        const auto *opened = client.await(1);
        NT_VERIFY(opened && opened->reply.ok());
        const Update page = *opened;
        NT_VERIFY(client.rowUsable(page, false));

        fx.host->queryCatalogueRoute(client.route, 2, playlist("fail-list"));
        const auto *failed = client.await(2);
        NT_VERIFY(failed != nullptr);
        NT_COMPARE(failed->reply.error.code, std::string("upstream_unavailable"));
        NT_VERIFY(fx.host->hasCatalogueRoute(client.route));
        NT_VERIFY2(client.rowUsable(page, false), "a failed detail request disabled the rows of the page");
    }

    void failedPageKeepsThePreviousPageUsable()
    {
        HostFixture fx;
        NT_VERIFY(fx.start());
        RouteClient client(*fx.host);
        fx.host->openCatalogueRoute(client.route, 1, std::string(extensionId), "home");
        const auto *opened = client.await(1);
        NT_VERIFY(opened && opened->reply.ok());
        const Update page = *opened;

        fx.host->queryCatalogueRoute(client.route, 2, Search{"fail", {}});
        NT_VERIFY2(client.rowUsable(page, false), "a pending search disabled the rows of the page");
        const auto *failed = client.await(2);
        NT_VERIFY(failed != nullptr);
        NT_COMPARE(failed->reply.error.code, std::string("upstream_unavailable"));
        NT_VERIFY2(client.rowUsable(page, false), "a failed search disabled the rows of the page");
    }

    void successfulReplyReplacesTheView()
    {
        HostFixture fx;
        NT_VERIFY(fx.start());
        RouteClient client(*fx.host);
        fx.host->openCatalogueRoute(client.route, 1, std::string(extensionId), "home");
        const auto *opened = client.await(1);
        NT_VERIFY(opened && opened->reply.ok());
        const Update page = *opened;

        fx.host->queryCatalogueRoute(client.route, 2, Search{"found", {}});
        const auto *searched = client.await(2);
        NT_VERIFY(searched && searched->reply.ok());
        const Update found = *searched;
        NT_VERIFY(!client.rowUsable(page, false));
        NT_VERIFY(client.rowUsable(found, false));

        fx.host->queryCatalogueRoute(client.route, 3, playlist("list-1"));
        const auto *listed = client.await(3);
        NT_VERIFY(listed && listed->reply.ok());
        const Update detail = *listed;
        NT_VERIFY(client.rowUsable(detail, true));
        NT_VERIFY(!client.rowUsable(found, false));

        // Leaving a detail for a page that cannot be loaded returns to the page before it.
        fx.host->queryCatalogueRoute(client.route, 4, Search{"fail", {}});
        const auto *failed = client.await(4);
        NT_VERIFY(failed && !failed->reply.ok());
        NT_VERIFY(!client.rowUsable(detail, true));
        NT_VERIFY(client.rowUsable(found, false));
    }
};

NT_MAIN(ExtensionCatalogueRoutesTest)
