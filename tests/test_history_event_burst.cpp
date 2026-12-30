// One user action can produce many listening history events. The history
// writer accepts a bounded number of commands at a time, so AppCore must pace
// a burst instead of dropping what does not fit.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"
#include "reco/RadioHistory.h"
#include "reco/RadioSession.h"

#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

using muzaiten::native::Json;

// More than the writer accepts at once, and as many rows as a large selection
// or a full Radio batch.
constexpr int kEvents = 60;

std::vector<Track> queueTracks()
{
    std::vector<Track> tracks;
    for (int i = 0; i < kEvents + 1; ++i) {
        Track track;
        track.path = "/music/burst-" + std::to_string(i) + ".flac";
        track.title = "Burst " + std::to_string(i);
        track.artistName = track.albumArtistName = "Burst Artist";
        track.durationMs = 180000;
        track.mpdCatalogue = true;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

} // namespace

class HistoryEventBurstTest final {
public:
    NT_SUITE(HistoryEventBurstTest)
        NT_CASE(removingManyRowsRecordsEveryRemoval)
        NT_CASE(largeRadioBatchRecordsEveryPick)
    NT_END_SUITE()

    void init()
    {
        using namespace muzaiten::domain;
        m_root = std::make_unique<nt::TempDir>("muzaiten-history-burst-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        m_generation = GenerationId::mint();
        const auto pair = HistoryPath::checked(AppPaths::resolveProfile(), m_generation);
        NT_VERIFY2(pair.has_value(), pair.has_value() ? "" : pair.error().detail.c_str());
        m_pair = *pair;
        std::optional<CoreResult<void>> opened;
        DomainCoordinator owner(*m_pair, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { opened = std::move(result); });
        NT_TRY_VERIFY_WITH_TIMEOUT(opened.has_value(), 10000);
        NT_VERIFY(opened->has_value());
        bool closed = false;
        owner.close([&] { closed = true; });
        NT_TRY_VERIFY_WITH_TIMEOUT(closed, 5000);

        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start({}, 10000, &m_generation), m_runtime->startupError());
        m_notices.clear();
        m_noticeConn = m_runtime->core().notice.connectScoped(
            [this](const std::string &text, int) { m_notices.push_back(text); });
    }

    void cleanup()
    {
        m_noticeConn.disconnect();
        if (m_runtime) m_runtime->shutdown();
        m_runtime.reset();
        m_pair.reset();
        m_env.reset();
        m_root.reset();
    }

    void removingManyRowsRecordsEveryRemoval()
    {
        auto &core = m_runtime->core();
        core.player()->resetQueue(queueTracks(), 0);
        Json rows = Json::array();
        for (int row = 1; row <= kEvents; ++row) rows.push_back(row);

        const auto reply = core.handleIpcCommand("queue-remove", Json{{"rows", std::move(rows)}});
        NT_COMPARE(muzaiten::native::getString(reply, "error"), std::string{});
        NT_COMPARE(core.player()->queue().size(), std::size_t{1});

        // Quitting straight after the edit must still keep every event.
        const bool clean = m_runtime->shutdown();
        NT_COMPARE(recorded("org.muzaiten.queue-removal/1").size(), expectedPaths().size());
        NT_COMPARE(recorded("org.muzaiten.queue-removal/1"), expectedPaths());
        NT_COMPARE(m_notices, std::vector<std::string>{});
        NT_VERIFY(clean);
    }

    void largeRadioBatchRecordsEveryPick()
    {
        auto &core = m_runtime->core();
        auto tracks = queueTracks();
        core.player()->resetQueue({tracks.front()}, 0);
        std::mt19937_64 rng(1);
        core.m_radioSession = std::make_unique<RadioSession>(std::vector<TrackScorer::Candidate>{},
            std::unordered_map<std::string, TrackScorer::Affinity>{}, std::unordered_map<std::string, double>{},
            0, 1'000'000'000, &rng);
        core.recordRadioPicks({tracks.begin() + 1, tracks.end()});
        core.m_radioSession.reset();

        const bool clean = m_runtime->shutdown();
        NT_COMPARE(recorded("org.muzaiten.radio-pick/1").size(), expectedPaths().size());
        NT_COMPARE(recorded("org.muzaiten.radio-pick/1"), expectedPaths());
        NT_COMPARE(m_notices, std::vector<std::string>{});
        NT_VERIFY(clean);
    }

private:
    static std::vector<std::string> expectedPaths()
    {
        std::vector<std::string> paths;
        for (const Track &track : queueTracks()) paths.push_back(track.path);
        paths.erase(paths.begin());
        return paths;
    }

    std::vector<std::string> recorded(std::string_view kind) const
    {
        std::vector<std::string> paths;
        const auto history = muzaiten::domain::HistoryStore::open(*m_pair);
        NT_VERIFY2(history.has_value(), history.has_value() ? "" : history.error().detail.c_str());
        const auto visited = RadioHistory::visitRuntime(*history, kind, [&](const Json &body) {
            const Json *track = muzaiten::native::getObject(body, "track");
            paths.push_back(track ? muzaiten::native::getString(*track, "path") : std::string{});
        });
        NT_VERIFY2(visited.has_value(), visited.has_value() ? "" : visited.error().detail.c_str());
        return paths;
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    muzaiten::domain::GenerationId m_generation = muzaiten::domain::GenerationId::mint();
    std::optional<muzaiten::domain::HistoryPath> m_pair;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    std::vector<std::string> m_notices;
    muzaiten::native::ScopedConnection m_noticeConn;
};

NT_MAIN(HistoryEventBurstTest)
