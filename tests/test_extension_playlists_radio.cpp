#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"
#include "native/Json.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
namespace nj = muzaiten::native;

std::string fixturePath()
{
    if (const char *overridePath = std::getenv("MUZAITEN_PLAYLISTS_RADIO_FIXTURE");
        overridePath && *overridePath != '\0') {
        return overridePath;
    }
    std::error_code ec;
    const fs::path p = nt::executableDir() / "../../tests/fixtures/extension_playlists_radio_fixture.py";
    const fs::path canon = fs::weakly_canonical(p, ec);
    return ec ? p.string() : canon.string();
}

class HostFixture {
public:
    nt::TempDir dir{"muzaiten-pr-test-"};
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

    bool add(const std::string &id)
    {
        const fs::path exe = dir.filePath("bin/" + id + ".py");
        if (!nt::copyFile(fixturePath(), exe)) return false;
        std::error_code ec;
        fs::permissions(exe, fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec,
                        fs::perm_options::replace, ec);
        if (ec) return false;
        const nj::Json manifest{
            {"manifest_version", 1},
            {"id", id},
            {"name", "Playlists & Radio Fixture"},
            {"version", "1.0"},
            {"executable", exe.string()},
            {"args", nj::Json::array({"--id", id})},
            {"protocol_versions", nj::Json::array({1})},
            {"capabilities", nj::Json::array({"actions"})},
            {"optional_capabilities", nj::Json::array({"playlists.write", "radio"})},
        };
        const fs::path manifestPath = fs::path(paths.manifestDirs.front()) / (id + ".extension.json");
        return nt::writeFile(manifestPath, manifest.dump());
    }

    bool open()
    {
        settings = std::make_unique<SettingsStore>(dir.filePath("state.sqlite").string());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings);
        return nt::waitFor([&] {
            return nj::getBool(host->handleIpc("extensions-status", nj::Json::object()), "storage_ready");
        }, 5000);
    }
};

} // namespace

class ExtensionPlaylistsRadioTest final {
public:
    NT_SUITE(ExtensionPlaylistsRadioTest)
    NT_CASE(playlistsWriteDiffConflictAndFeedback)
    NT_CASE(radioStartNextTuneAndQueueScreenChipBar)
    NT_CASE(catalogueWireDecodesReleaseDateTrackNumberLikeStatusAndDynamicDetail)
    NT_END_SUITE()

    void playlistsWriteDiffConflictAndFeedback()
{
    HostFixture fx;
    const std::string extId = "example.pr";
    NT_VERIFY(fx.add(extId));
    NT_VERIFY(fx.open());
    NT_VERIFY(fx.host->setEnabled(extId, true, false, {"playlists.write", "radio"}));

    // 1. List playlists
    std::optional<Async::Result<ExtensionPlaylistList>> listRes;
    fx.host->listExtensionPlaylists(extId, {}, [&](auto res) { listRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return listRes.has_value(); }, 5000));
    NT_VERIFY(listRes->ok());
    NT_COMPARE(listRes->value->playlists.size(), std::size_t{1});
    NT_COMPARE(listRes->value->playlists.front().id, std::string("pl-1"));
    NT_VERIFY(listRes->value->playlists.front().editable);

    // 2. Read playlist with duplicate entries carrying distinct occurrence keys
    std::optional<Async::Result<ExtensionPlaylistDetail>> readRes;
    fx.host->readExtensionPlaylist(extId, "pl-1", {}, [&](auto res) { readRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return readRes.has_value(); }, 5000));
    NT_VERIFY(readRes->ok());
    NT_COMPARE(readRes->value->revision, std::string("rev-1"));
    NT_COMPARE(readRes->value->items.size(), std::size_t{3});
    NT_COMPARE(readRes->value->items.at(0).occurrenceKey, std::string("set-1"));
    NT_COMPARE(readRes->value->items.at(2).occurrenceKey, std::string("set-3"));

    // 3. Apply diff: add vid-c, move set-3 before set-1, remove set-2
    ExtensionPlaylistDiffOp addOp;
    addOp.op = "add";
    addOp.item = "vid-c";
    ExtensionPlaylistDiffOp moveOp;
    moveOp.op = "move_before";
    moveOp.occurrenceKey = "set-3";
    moveOp.beforeOccurrenceKey = "set-1";
    ExtensionPlaylistDiffOp removeOp;
    removeOp.op = "remove";
    removeOp.occurrenceKey = "set-2";
    std::optional<Async::Result<ExtensionPlaylistApplyResult>> applyRes;
    fx.host->applyExtensionPlaylistDiff(extId, "pl-1", "rev-1",
                                        {addOp, moveOp, removeOp}, [&](auto res) { applyRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return applyRes.has_value(); }, 5000));
    NT_VERIFY(applyRes->ok());
    NT_COMPARE(applyRes->value->revision, std::string("rev-2"));
    NT_COMPARE(applyRes->value->occurrenceKeys.size(), std::size_t{3});
    NT_COMPARE(applyRes->value->occurrenceKeys.at(0).second, std::string("set-3"));
    NT_COMPARE(applyRes->value->occurrenceKeys.at(1).second, std::string("set-1"));
    NT_COMPARE(applyRes->value->occurrenceKeys.at(2).first, std::string("vid-c"));

    // 4. Stale expected_revision must fail cleanly with revision_conflict
    std::optional<Async::Result<ExtensionPlaylistApplyResult>> conflictRes;
    fx.host->applyExtensionPlaylistDiff(extId, "pl-1", "rev-1",
                                        {addOp}, [&](auto res) { conflictRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return conflictRes.has_value(); }, 5000));
    NT_VERIFY(!conflictRes->ok());
    NT_COMPARE(conflictRes->error.code, std::string("revision_conflict"));

    // 5. Track feedback
    std::optional<Async::Result<ExtensionTrackFeedbackResult>> fbRes;
    fx.host->sendTrackFeedback(extId, "vid-a", "like", [&](auto res) { fbRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return fbRes.has_value(); }, 5000));
    NT_VERIFY(fbRes->ok());
    NT_COMPARE(fbRes->value->feedback, std::string("like"));
}

    void radioStartNextTuneAndQueueScreenChipBar()
{
    HostFixture fx;
    const std::string extId = "example.pr";
    NT_VERIFY(fx.add(extId));
    NT_VERIFY(fx.open());
    NT_VERIFY(fx.host->setEnabled(extId, true, false, {"playlists.write", "radio"}));

    // 1. Seed radio from local track metadata
    ExtensionRadioSeed seed;
    seed.kind = "track";
    seed.title = "Stargazer";
    seed.artist = "Rainbow";
    seed.durationMs = 506000;
    std::optional<Async::Result<ExtensionRadioPage>> startRes;
    fx.host->startExtensionRadio(extId, seed, {}, [&](auto res) { startRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return startRes.has_value(); }, 5000));
    NT_VERIFY(startRes->ok());
    NT_COMPARE(startRes->value->tracks.size(), std::size_t{2});
    NT_COMPARE(startRes->value->chips.size(), std::size_t{3});
    NT_COMPARE(startRes->value->nextCursor, std::string("cursor-2"));

    // 2. Paginate continuation via radio.next
    std::optional<Async::Result<ExtensionRadioPage>> nextRes;
    fx.host->nextExtensionRadio(extId, startRes->value->sessionId, startRes->value->nextCursor,
                                [&](auto res) { nextRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return nextRes.has_value(); }, 5000));
    NT_VERIFY(nextRes->ok());
    NT_COMPARE(nextRes->value->tracks.size(), std::size_t{1});
    NT_VERIFY(nextRes->value->nextCursor.empty());

    // 3. Retune via radio.tune chip
    std::optional<Async::Result<ExtensionRadioPage>> tuneRes;
    fx.host->tuneExtensionRadio(extId, startRes->value->sessionId, "discover",
                                [&](auto res) { tuneRes = std::move(res); });
    NT_VERIFY(nt::waitFor([&] { return tuneRes.has_value(); }, 5000));
    NT_VERIFY(tuneRes->ok());
    NT_COMPARE(tuneRes->value->tracks.front().title, std::string("Tuned discover 1"));
    NT_VERIFY(tuneRes->value->chips.at(2).active);
}

    void catalogueWireDecodesReleaseDateTrackNumberLikeStatusAndDynamicDetail()
{
    const nj::Json trackObj{
        {"ref", nj::Json{{"service", "ytm"}, {"item", "recording"}, {"key", "vid-1"}}},
        {"subject_kind", "recording"},
        {"listing", nj::Json{
            {"service", "ytm"},
            {"item", "recording"},
            {"key", "vid-1"},
            {"playable", true},
        }},
        {"fields", nj::Json{
            {"title", "Sebep"},
            {"released", "2024"},
            {"duration_ms", 154000},
        }},
        {"release", nj::Json{
            {"title", "Single Album"},
            {"ref", nj::Json{{"service", "ytm"}, {"item", "release"}, {"key", "MPREb_1"}}},
        }},
        {"track_number", 4},
        {"disc_number", 2},
        {"like_status", "like"},
    };
    const nj::Json reply{
        {"item", nj::Json{
            {"ref", nj::Json{{"service", "ytm"}, {"item", "playlist"}, {"key", "RDAMVM1"}}},
            {"subject_kind", "playlist"},
            {"fields", nj::Json{{"title", "My Mix"}}},
        }},
        {"items", nj::Json::array({trackObj})},
        {"is_dynamic", true},
    };
    const ExtensionCatalogue::Detail query{
        {"ytm", "playlist", "RDAMVM1"},
        ExtensionCatalogue::SubjectKind::Playlist,
        {},
        50,
    };
    const auto decoded = ExtensionCatalogue::Wire::decode(reply, query);
    NT_VERIFY(decoded.has_value());
    NT_VERIFY(decoded->detailDynamic);
    NT_COMPARE(decoded->detailItems.size(), std::size_t{1});
    const auto &item = decoded->detailItems.front();
    NT_VERIFY(item.release.has_value());
    NT_COMPARE(item.release->title, std::string("Single Album"));
    NT_COMPARE(item.trackNumber.value_or(0), 4);
    NT_COMPARE(item.discNumber.value_or(0), 2);
    NT_COMPARE(item.playability(), ExtensionCatalogue::Playability::Playable);
    NT_COMPARE(item.likeStatus, std::string("like"));
    const auto *released = std::get_if<std::string>(&item.fields.released);
    NT_VERIFY(released != nullptr);
    NT_COMPARE(*released, std::string("2024"));
}

};

NT_MAIN(ExtensionPlaylistsRadioTest)
