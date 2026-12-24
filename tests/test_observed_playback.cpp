#include "NativeTestSupport.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionCatalogue.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/ObservedExport.h"
#include "runtime/ObservedPlayback.h"
#include "runtime/ObservedPlaylists.h"
#include "runtime/QueueSession.h"

#include <cstddef>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <vector>

namespace {
using Object = muzaiten::native::Json;
using Array = muzaiten::native::Json;
namespace nj = muzaiten::native;

class SilentBackend final : public PlaybackBackend {
public:
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 0; }
    void setProfile(const PlaybackProfile &) override {}
    void prepareNext(const std::string &) override {}
    void play(const std::string &) override {}
    void loadPaused(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
};
} // namespace

int main()
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);

#define CHECK(...)                                                                 \
    do {                                                                           \
        if (!(__VA_ARGS__)) {                                                      \
            std::fprintf(stderr, "Line %d: %s\n", __LINE__, #__VA_ARGS__);         \
            return 1;                                                              \
        }                                                                          \
    } while (false)

    nt::TempDir dir;
    CHECK(dir.isValid());
    AppPaths::Profile profile;
    profile.data = dir.filePathString("data");
    ObservedPlaylists store(profile);
    Object track{{"kind", "recording"}, {"title", "Song"}, {"playable", "playable"},
                 {"source", Object{{"service", "music"}, {"item", "recording"}, {"key", "subject"}}},
                 {"listing", Object{{"service", "music"}, {"item", "video"}, {"key", "delivery"}}},
                 {"source_extension", "forged"}, {"source_account", "forged"}, {"source_generation", 99},
                 {"path", "/unverified"}, {"action", "stale"}};
    auto missing = track;
    missing["playable"] = "unplayable";
    Object detail{{"kind", "item"}, {"collection_kind", "finite"}, {"ordering", "manual"},
                  {"session", Object{{"extension_id", "provider"}, {"connection_id", "connection"}, {"connection_generation", 2}}},
                  {"item", Object{{"kind", "playlist"}, {"title", "Mix"},
                                  {"source", Object{{"service", "music"}, {"item", "playlist"}, {"key", "PL"}}}}},
                  {"items", Array::array({track, missing, track})}, {"total_count", 3}, {"has_more", false}};
    ExtensionRouteEntry provider;
    provider.id = "provider";
    provider.valid = provider.enabled = provider.usesConnections = provider.grantedMediaResolve = true;
    provider.services = {"music"};
    provider.activeConnectionId = "connection";
    provider.activeAccountId = "account";
    provider.accountPinsByConnection["connection"] = "account";
    auto routing = ServiceRoutingTable::build({provider});
    CHECK(store.observe(detail).empty());
    detail["account_pin"] = "forged";
    CHECK(ObservedPlayback::bindObservation(detail, *routing));
    const auto saved = store.observe(detail);
    const auto rows = nj::getArrayOrEmpty(saved, "items");
    CHECK(rows.size() == 3 && !rows[0].contains("path") && !rows[0].contains("action"));
    const auto edited = store.commit(nj::getString(saved, "id"), nj::getString(saved, "revision"),
        Array::array({rows[2], rows[1], rows[0]}));
    const auto copy = store.fork("Restored", nj::getArrayOrEmpty(edited, "items"));
    CHECK(nj::getBool(copy, "independent") && nj::getString(copy, "account").empty());
    CHECK(nj::getString(saved, "account") == "account" && nj::getString(rows[0], "source_account") == "account");
    std::optional<ExtensionCatalogue::Session> live = ExtensionCatalogue::Session{"provider", "fingerprint", 4, {"connection", 2}};
    auto ready = [&](const Track &) { return live; };
    const auto play = [&](const Object &record, std::string occurrence = {}) {
        return ObservedPlayback::select(record, nj::getString(record, "revision"), occurrence, *routing, ready);
    };
    CHECK(play(saved) && play(edited));
    CHECK(!ObservedPlayback::select(edited, nj::getString(saved, "revision"), {}, *routing, ready));
    const auto items = nj::getArrayOrEmpty(copy, "items");
    const auto id = [&](size_t i) { return nj::getString(items[i], "occurrence_id"); };
    CHECK(!play(copy, id(1)) && !play(copy, "missing"));
    const auto selected = play(copy, id(2));
    CHECK(selected && selected->tracks.size() == 2 && selected->start == 1);
    CHECK(selected->rows == (std::vector<std::size_t>{0, 2}) && selected->occurrences == (std::vector<std::string>{id(0), id(2)}));
    CHECK(selected->tracks[0].path == MediaRef{"provider", "delivery"}.toUri());
    CHECK(selected->tracks[0].extensionConnectionId == "connection");
    live->connection.generation = 3;
    CHECK(play(copy) && play(edited));
    live->connection.generation = 0;
    CHECK(!play(copy));
    live->connection = {"other", 2};
    CHECK(!play(edited));
    live.reset();
    CHECK(!play(copy));
    live = ExtensionCatalogue::Session{"provider", "fingerprint", 5, {"connection", 2}};
    provider.accountPinsByConnection.clear();
    routing = ServiceRoutingTable::build({provider});
    CHECK(!play(copy) && !ObservedPlayback::bindObservation(detail, *routing));
    auto detached = items.at(0);
    detached.erase("source_generation");
    provider.accountPinsByConnection["connection"] = "account";
    routing = ServiceRoutingTable::build({provider});
    CHECK(!play(store.fork("Detached", Array::array({detached}))));
    auto queued = detached;
    queued.erase("listing");
    queued["item"] = "subject";
    queued["queue_source"] = true;
    CHECK(play(store.fork("Queue addition", Array::array({queued}))));
    queued["source_account"] = "other";
    CHECK(!play(store.fork("Other account", Array::array({queued}))));
    CHECK(!play(store.fork("File", Array::array({Object{{"kind", "track"}, {"path", "/unverified"}, {"title", "File"}}}))));

    const auto reconnect = [&](const std::string &connection, const std::string &account) {
        provider.activeConnectionId = connection;
        provider.activeAccountId = account;
        provider.accountPinsByConnection[connection] = account;
        routing = ServiceRoutingTable::build({provider});
        live->connection = {connection, 1};
        detail["session"] = Object{{"extension_id", "provider"}, {"connection_id", connection},
                                   {"connection_generation", 1}};
    };
    auto retired = detail;
    reconnect("c2", "other");
    CHECK(!play(edited) && !play(copy) && !ObservedPlayback::bindObservation(retired, *routing));
    CHECK(ObservedPlayback::bindObservation(detail, *routing));
    const auto other = store.observe(detail);
    CHECK(play(other) && other["id"] != saved["id"]);
    const auto count = store.list().size();
    reconnect("c3", "account");
    const auto restored = play(edited);
    CHECK(!play(other) && play(copy) && restored && restored->tracks[0].extensionConnectionId == "c3");
    CHECK(ObservedPlayback::bindObservation(detail, *routing));
    CHECK(store.observe(detail)["id"] == saved["id"] && store.list().size() == count);
    CHECK(store.lookup("music", "account", "PL")["revision"] == edited["revision"]);
    CHECK(nj::getArrayOrEmpty(store.read(nj::getString(saved, "id"), nj::getString(saved, "revision")), "items") == rows);
    CHECK(!play(store.fork("Mixed", Array::array({rows[0], nj::getArrayOrEmpty(other, "items")[0]}))));
    auto mismatched = other;
    mismatched["items"] = rows;
    CHECK(!play(mismatched));
    provider.grantedMediaResolve = false;
    routing = ServiceRoutingTable::build({provider});
    CHECK(!play(copy));
    provider.grantedMediaResolve = true;
    provider.accountPinsByConnection["c3"] = "other";
    routing = ServiceRoutingTable::build({provider});
    CHECK(!play(copy) && !ObservedPlayback::bindObservation(detail, *routing));

    Database db("savedplay-lib");
    PlaylistDatabase playlists("savedplay-pl");
    SettingsStore state(dir.filePathString("state.sqlite"));
    PlayerCore player(new SilentBackend());
    QueueSession session(player, db, playlists, state);
    CHECK(session.loadQueueState());
    std::vector<Track> selectedTracks(selected->tracks.begin(), selected->tracks.end());
    player.resetQueue(selectedTracks, selected->start);
    std::vector<std::ptrdiff_t> selectedRowsSigned;
    for (const auto r : selected->rows) selectedRowsSigned.push_back(static_cast<std::ptrdiff_t>(r));
    session.linkObserved(copy, selected->occurrences, {2, 0}, true);
    CHECK(!session.hasObservedLink());
    session.linkObserved(copy, selected->occurrences, selectedRowsSigned, true);
    CHECK(session.observedId() == nj::getString(copy, "id"));
    player.removeRows({0});
    const auto diff = session.observedDiff(store, Object::object());
    CHECK(nj::getArrayOrEmpty(diff, "items") == Array::array({items[1], items[2]}));
    CHECK(nj::getArrayOrEmpty(diff, "hunks").size() == 1
        && nj::getString(nj::getArrayOrEmpty(diff, "hunks")[0], "occurrence_id") == id(0));

    const auto exported = store.exportMzt(nj::getString(copy, "id"), nj::getString(copy, "revision"));
    const std::filesystem::path path = dir.filePath("saved.mzt");
    const std::string pathStd = path.string();
    CHECK(!ObservedExport::publish(exported, "relative.mzt"));
    CHECK(!ObservedExport::publish(exported, dir.filePathString("saved.txt")));
    CHECK(!ObservedExport::publish(Object{{"mzt_base64", "YWJj"}}, pathStd) && !nt::fileExists(path));
    CHECK(ObservedExport::publish(exported, pathStd));
    CHECK(!ObservedExport::publish(exported, pathStd));
    std::error_code linkEc;
    std::filesystem::create_symlink(path, dir.filePath("link.mzt"), linkEc);
    CHECK(!linkEc && !ObservedExport::publish(exported, dir.filePathString("link.mzt")));
    const auto writtenBytes = nt::readFileBytes(path);
    const auto decoded = nj::fromBase64(nj::getString(exported, "mzt_base64"));
    CHECK(writtenBytes.has_value() && decoded.has_value() && *writtenBytes == *decoded);
    struct stat st{};
    CHECK(::stat(pathStd.c_str(), &st) == 0);
    CHECK((st.st_mode & (S_IRGRP | S_IROTH)) == 0);
    std::fprintf(stdout, "Observed playback and export checks passed\n");
    return 0;
}
