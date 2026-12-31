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

constexpr std::string_view extensionId = "example.catalogue.actions";

// The key of the selected row names the continuation token that the action returns.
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
             params={"account": "action-account", "name": "Action Account"})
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
        if method == "catalogue.page":
            rows = [track(key, "Row") for key in ("null", "size-1", "size-512", "size-513")]
            actions = [{"type": "action", "action": "invoke", "label": "Play", "id": "play-all",
                        "subject": {"row": row}} for row in range(len(rows))]
            send("reply", id=rid, result=dict(context, items=rows, next=None,
                 presentation={"pm_version": 1, "components": actions}))
        elif method == "actions.invoke":
            wanted = params["subject"]["key"]
            token = None if wanted == "null" else "t" * int(wanted.removeprefix("size-"))
            send("reply", id=rid, result=dict(context, kind=params["outcome"], next=token,
                 binding={name: params[name] for name in ("action", "route_serial", "subject")},
                 items=[{"item": "song-1", "title": "Song One"}]))
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY";

class HostFixture {
public:
    nt::TempDir dir{"muzaiten-catalogue-actions-"};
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
            {"name", "Catalogue Actions Fixture"},
            {"version", "1.0.0"},
            {"executable", exe.string()},
            {"args", nj::Json::array({id})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"connections", "catalogue", "media.resolve", "actions"})},
            {"actions", nj::Json::array({nj::Json{
                {"id", "play-all"}, {"label", "Play all"}, {"placement", "catalogue"}, {"input", "none"},
                {"catalogue", nj::Json{{"outcome", "play-now"}}},
            }})},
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

struct Outcome {
    std::string token;
    bool accepted = false;
    nj::Json fromButton, fromRow;
};

} // namespace

class ExtensionCatalogueActionsTest final {
public:
    NT_SUITE(ExtensionCatalogueActionsTest)
    NT_CASE(queueOutcomeAcceptsEveryDocumentedToken)
    NT_CASE(continuationKeepsALongToken)
    NT_END_SUITE()

    void queueOutcomeAcceptsEveryDocumentedToken()
    {
        HostFixture fx;
        NT_VERIFY(fx.start());
        const std::string route = nt::randomUuid();
        std::optional<Update> shown;
        const auto connection = fx.host->catalogueUpdated.connectScoped([&](const Update &update) {
            if (update.route == route) shown = update;
        });
        fx.host->openCatalogueRoute(route, 1, std::string(extensionId), "home");
        NT_VERIFY(nt::waitFor([&] { return shown.has_value(); }, 5000));
        NT_VERIFY2(shown->reply.ok(), shown->reply.error.code);
        const auto &result = *shown->reply.value;
        const auto &rows = std::get<Page>(result.content).items;

        std::vector<Outcome> outcomes{{"", true, {}, {}}, {"t", true, {}, {}},
            {std::string(512, 't'), true, {}, {}}, {std::string(513, 't'), false, {}, {}}};
        NT_COMPARE(rows.size(), outcomes.size());
        NT_COMPARE(result.presentation.components.size(), outcomes.size());
        for (std::size_t row = 0; row < outcomes.size(); ++row) {
            auto &outcome = outcomes[row];
            ActionSelection button{route, 1, false, result.session,
                result.presentation.components.at(row).actionIndex, rows.at(row).source.ref, 0};
            fx.host->invokeCatalogueAction(button, nj::Json::object(),
                [&](nj::Json value) { outcome.fromButton = std::move(value); });
            DirectActionSelection direct;
            direct.route = route;
            direct.serial = 1;
            direct.session = result.session;
            direct.items = {DirectActionItem::fromItem(rows.at(row), row)};
            direct.action = "play-all";
            fx.host->invokeDirectCatalogueAction(direct,
                [&](nj::Json value) { outcome.fromRow = std::move(value); });
            NT_VERIFY(nt::waitFor([&] { return !outcome.fromButton.is_null() && !outcome.fromRow.is_null(); }, 5000));
            for (const auto *reply : {&outcome.fromButton, &outcome.fromRow}) {
                NT_VERIFY2(reply->contains("queue") == outcome.accepted,
                    rows.at(row).source.ref.key + ": " + reply->dump().substr(0, 200));
                if (outcome.accepted) NT_COMPARE(nj::getString(*reply, "next"), outcome.token);
            }
        }
    }

    void continuationKeepsALongToken()
    {
        HostFixture fx;
        NT_VERIFY(fx.start());
        const auto rows = fx.host->extensions();
        const auto row = std::ranges::find(rows, extensionId, &ExtensionStatus::id);
        NT_VERIFY(row != rows.end() && !row->connections.empty());
        const Session session{std::string(extensionId), {}, 0, row->connections.front().ref};
        const Reference list{"synthetic", "playlist", "list-1"};
        ExtensionHost::CatalogueOwner owner;
        NT_VERIFY(!fx.host->seedDetailContinuationCursor(
            owner, session, list, SubjectKind::Playlist, 50, std::string(512, 't')).empty());
        NT_VERIFY(fx.host->seedDetailContinuationCursor(
            owner, session, list, SubjectKind::Playlist, 50, std::string(513, 't')).empty());
        fx.host->closeCatalogue(owner);
    }
};

NT_MAIN(ExtensionCatalogueActionsTest)
