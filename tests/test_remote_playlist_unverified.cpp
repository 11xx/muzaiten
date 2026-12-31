#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Creating a playlist on a service that answers in a way the player cannot read.
class RemotePlaylistUnverifiedTest final {
public:
    NT_SUITE(RemotePlaylistUnverifiedTest)
        NT_CASE(unreadableAnswerIsNotAFailure)
    NT_END_SUITE()

private:
    static constexpr std::string_view helper = R"PY(#!/usr/bin/python3
import json, sys

def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

context = {}
for line in sys.stdin:
    msg = json.loads(line)
    kind, method = msg["type"], msg.get("method")
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": "fixture.unverified", "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", params={"account": "acct", "name": "Account"}, deadline_ms=4000)
    elif kind == "reply" and "connection" in msg.get("result", {}):
        context = {key: msg["result"][key] for key in ("connection", "generation")}
        for cap in ("catalogue", "media.resolve", "playlists.write"):
            send("notify", name="status", data=dict(context, capability=cap, state="ready"))
    elif kind == "request":
        if method == "playlists.apply_diff":
            title = msg["params"]["ops"][0]["title"]
            if title == "Refused":
                send("reply", id=msg["id"], error=dict(context, code="revision_conflict"))
            else:
                # The playlist exists by now, but the answer lacks its revision.
                send("reply", id=msg["id"], result=dict(context, playlist_id="created"))
        elif method == "catalogue.page":
            send("reply", id=msg["id"], result=dict(context, items=[], next=None, total_count=0))
        elif method == "shutdown":
            send("reply", id=msg["id"], result={})
            break
        else:
            send("reply", id=msg["id"], error=dict(context, code="unsupported"))
)PY";

    static Json create(JsonIpcClient &client, const std::string &connection, const std::string &title)
    {
        const Json review = client.request("queue-playlist-remote",
            {{"action", "review"}, {"extension", "fixture.unverified"}, {"connection", connection}, {"mode", "create"},
             {"remote_playlist", ""}, {"title", title}, {"description", ""}, {"items", Json::array({"trk-a"})}});
        if (!jBool(review, "ok")) return review;
        return client.request("queue-playlist-remote",
            {{"action", "commit"}, {"confirmed", true}, {"review_token", jStr(review, "review_token")}});
    }

    void unreadableAnswerIsNotAFailure()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        const std::string manifests = joinPath(fx.stateRoot, "data/extensions");
        const std::string script = joinPath(fx.tempDir.pathString(), "helper.py");
        NT_VERIFY(mkpath(manifests) && nt::writeFile(script, helper) && chmodFile(script, 0700));
        const Json manifest{
            {"manifest_version", 1}, {"id", "fixture.unverified"}, {"name", "Fixture"}, {"version", "1.0.0"},
            {"executable", script}, {"protocol_versions", Json::array({1})},
            {"capabilities", Json::array({"connections", "catalogue", "media.resolve", "playlists.write"})},
            {"services", Json::array({"wsvc"})},
            {"service_items", {{"recording", {{"service", "wsvc"}, {"item", "recording"}, {"playable", true}}},
                               {"playlist", {{"service", "wsvc"}, {"item", "playlist"}}}}},
            {"destinations", Json::array({{{"id", "home"}, {"label", "Home"}}})},
        };
        NT_VERIFY(nt::writeFile(joinPath(manifests, "fixture.unverified.extension.json"), jDump(manifest)));
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("hello", {{"client_id", "unverified-test"}, {"access_tier", "admin"}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return jBool(client.request("extensions-status"), "storage_ready"); }, 10000));
        NT_VERIFY(jBool(client.request("extensions-enable", {{"id", "fixture.unverified"}}), "ok"));
        NT_VERIFY(jBool(client.request("extensions-connect", {{"id", "fixture.unverified"}}), "ok"));
        Json destinations;
        NT_VERIFY2(nt::waitFor([&] {
            destinations = client.request("queue-playlist-remote", {{"action", "destinations"}, {"standalone", true}});
            return !jArr(destinations, "destinations").empty();
        }, 10000), jDump(destinations).c_str());
        const std::string connection = jStr(jArr(destinations, "destinations").at(0), "connection");

        const Json unread = create(client, connection, "Evening");
        NT_COMPARE(jBool(unread, "ok"), false);
        NT_COMPARE(jStr(unread, "code"), "playlist_edit_uncertain");
        const Json refused = create(client, connection, "Refused");
        NT_COMPARE(jBool(refused, "ok"), false);
        NT_COMPARE(jStr(refused, "code"), "revision_conflict");
    }
};

NT_MAIN(RemotePlaylistUnverifiedTest)
