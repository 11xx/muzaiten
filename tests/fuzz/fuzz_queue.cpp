#include "FuzzTarget.h"

#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// Plays nothing and changes state at once.
class SilentBackend final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { start(url, State::Playing); }
    void loadPaused(const std::string &url) override { start(url, State::Paused); }
    void prepareNext(const std::string &url) override { m_prepared = url; }
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override
    {
        noteTransportRequest();
        m_source.clear();
        m_prepared.clear();
        m_state = State::Stopped;
    }
    void seek(std::int64_t) override { noteTransportRequest(); }
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180'000; }
    void onGaplessTrackAdvanced() override { m_source = std::exchange(m_prepared, {}); }

    void reachEnd()
    {
        if (m_state != State::Playing) return;
        if (!m_prepared.empty()) {
            preparedTrackStarted();
        } else {
            m_state = State::Stopped;
            finished();
        }
    }

private:
    void start(const std::string &url, State state)
    {
        noteTransportRequest();
        m_source = url;
        m_prepared.clear();
        m_state = state;
    }

    std::string m_source, m_prepared;
    State m_state = State::Stopped;
};

using Order = std::vector<std::string>;

Order order(const PlayerCore &player)
{
    Order ids;
    for (const Track &track : player.queue()) ids.push_back(track.queueOccurrenceId);
    return ids;
}

Order without(const Order &ids, const std::unordered_set<std::string> &omitted)
{
    Order kept;
    std::ranges::copy_if(ids, std::back_inserter(kept), [&](const auto &id) { return !omitted.contains(id); });
    return kept;
}

}

// Reads the input as a list of listener actions and compares every edit with
// what it means for the order of the queue. Each action takes three bytes.
int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size)
{
    using muzaiten::native::EventLoop;
    // The player asks for the time until it is destroyed.
    std::int64_t now = 1'000;
    EventLoop loop;
    auto *backend = new SilentBackend;
    PlayerCore player(backend, &loop);
    player.seedRandom(1);
    player.setClock([&now] { return now; });
    player.setSessionClock([&now] { return now; }, [&now] { return now; });

    int made = 0;
    const auto tracks = [&made](int count) {
        std::vector<Track> added;
        for (int i = 0; i < count; ++i) {
            Track track;
            track.path = "/music/" + std::to_string(made++) + ".flac";
            track.title = track.path;
            track.durationMs = 180'000;
            added.push_back(std::move(track));
        }
        return added;
    };

    const std::size_t actions = std::min<std::size_t>(size / 3, 64);
    for (std::size_t step = 0; step < actions; ++step) {
        const int action = data[3 * step] % 18;
        const int a = data[3 * step + 1], b = data[3 * step + 2];
        const int length = static_cast<int>(player.queue().size());
        const Order before = order(player);
        const std::uint64_t revision = player.queueRevision();
        const std::string playing = player.currentOccurrenceId();
        const int row = length > 0 ? a % length : 0;
        std::unordered_set<std::string> chosen;
        std::vector<int> rows;
        for (int i = 0; i < length && i < 8; ++i)
            if ((b >> i & 1) != 0) {
                const int at = (row + i) % length;
                if (chosen.insert(before[static_cast<std::size_t>(at)]).second) rows.push_back(at);
            }
        now += 250;

        bool edit = true;
        switch (action) {
        case 0: player.appendTracks(tracks(1 + b % 3)); break;
        case 1: player.insertTracksAt(a % (length + 1), tracks(1 + b % 3)); break;
        case 2: player.playTracksNext(tracks(1 + b % 3)); break;
        case 3: player.moveRows(rows, a % (length + 1)); break;
        case 4: player.removeRows(rows); break;
        case 5: player.clearKeepingCurrent(); break;
        default: edit = false;
        }
        const Order after = order(player);
        if (edit) {
            if (action <= 2) {
                const std::unordered_set<std::string> old(before.begin(), before.end());
                std::unordered_set<std::string> added;
                for (const auto &id : after) if (!old.contains(id)) added.insert(id);
                fuzz::require(added.size() == static_cast<std::size_t>(1 + b % 3), "every new song is added");
                fuzz::require(without(after, added) == before, "adding songs keeps the rest in order");
            } else if (action == 3) {
                Order expected, moved;
                for (int i = 0; i <= length; ++i) {
                    if (i == a % (length + 1)) expected.push_back({});
                    if (i == length) break;
                    const auto &id = before[static_cast<std::size_t>(i)];
                    (chosen.contains(id) ? moved : expected).push_back(id);
                }
                const auto gap = expected.erase(std::ranges::find(expected, std::string{}));
                expected.insert(gap, moved.begin(), moved.end());
                fuzz::require(after == expected, "moving puts the chosen songs at the gap and keeps the rest");
            } else if (action == 4) {
                fuzz::require(after == without(before, chosen), "removing takes only the chosen songs");
            }
            if (after != before) {
                fuzz::require(player.queueRevision() != revision, "an edit changes the revision");
                // Undo refuses to take away the song that plays.
                const bool started = action <= 2 && player.currentOccurrenceId() != playing;
                const bool undone = player.undoQueueEdit();
                fuzz::require(undone || started, "an edit can be undone");
                fuzz::require(order(player) == (undone ? before : after), "undo restores the order or changes nothing");
                if (undone) {
                    fuzz::require(player.redoQueueEdit(), "an undone edit can be repeated");
                    fuzz::require(order(player) == after, "redo restores the edit");
                }
            }
            if (!playing.empty() && std::ranges::contains(after, playing) && std::ranges::contains(before, playing))
                fuzz::require(player.currentOccurrenceId() == playing, "an edit does not change the song that plays");
        }
        switch (action) {
        case 6: if (length > 0) player.playAt(row); break;
        case 7: player.next(); break;
        case 8: player.previous(); break;
        case 9: player.togglePlayPause(); break;
        case 10: player.stop(); break;
        case 11: backend->reachEnd(); break;
        case 12: player.setRepeatMode(static_cast<RepeatMode>(a % 3)); break;
        case 13: player.setShuffleMode((a & 1) != 0 ? ShuffleMode::Queue : ShuffleMode::Off); break;
        case 14: static_cast<void>(player.undoQueueEdit()); break;
        case 15: static_cast<void>(player.redoQueueEdit()); break;
        case 16: player.armStopAfterCompletions(1 + a % 3); break;
        case 17: player.cancelStopAfter(); break;
        default: break;
        }
        while (loop.runOnce(0)) {}

        const Order settled = order(player);
        const int count = static_cast<int>(settled.size());
        fuzz::require(player.queueIndex() >= -1 && player.queueIndex() < count, "the current row exists");
        fuzz::require(player.playNextInsertIndex() >= -1 && player.playNextInsertIndex() <= count, "Play Next points into the queue");
        fuzz::require(std::unordered_set(settled.begin(), settled.end()).size() == settled.size(), "every row has its own ID");
        fuzz::require(!std::ranges::contains(settled, std::string{}), "no row lacks an ID");
        if (player.queueIndex() >= 0 && !player.currentOccurrenceId().empty())
            fuzz::require(settled[static_cast<std::size_t>(player.queueIndex())] == player.currentOccurrenceId(),
                "the current row is the current song");
    }
    return 0;
}
