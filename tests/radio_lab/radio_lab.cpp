// Plays Radio to synthetic listeners and prints one JSON line per listener.
//
// Every listener owns a generated library, a listening history and a hidden
// taste. Radio sees tags, measurements, ratings and history. It never sees the
// taste, which alone decides whether a pick is heard or skipped. The random
// draws behind a decision depend on the listener, the session and the song, so
// two builds of Radio meet the same listener in the same mood and can be
// compared pair by pair. tools/radio-compare does that comparison.
//
// The program uses only the public interface of RadioSession. Where a build has
// noteSkipped() and returnPicks(), an early skip is reported and the picks that
// wait are drawn again.

#include "core/Track.h"
#include "reco/RadioSession.h"
#include "reco/TrackScorer.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr int kStyles = 20;
constexpr int kParents = 6;
constexpr int kLatent = 12;
constexpr int kEmbedding = 32;
constexpr std::int64_t kNow = 1'900'000'000;
constexpr std::int64_t kDay = 86'400;
// The defaults of the runtime: AppCoreInternal.h.
constexpr int kBatch = 15;
constexpr int kRefillThreshold = 5;

using Vec = std::array<double, kLatent>;

struct Options {
    int first = 1;
    int count = 40;
    int sessions = 12;
    int length = 25;
    int artists = 400;
    int perArtist = 12;
    int exploration = 30;
    int poolSize = 2500;
    double analyzed = 1.0;   // share of songs with measurements
    double compared = 1.0;   // share of those with a sound comparison too
    double tagged = 0.88;    // share of songs with any genre tag
    double baseline = 0.5;   // cosine two unrelated songs share
    double steered = 0.5;    // share of sessions with something unwanted today
    bool drift = false;
    TrackScorer::Weights weights;
};

struct Song {
    Vec latent{};
    int artist = 0;
    int style = 0;
    double liking = 0.0;
    double bpm = 0.0;
    double energy = 0.0;
    bool analyzed = false;
    TrackScorer::Candidate candidate;
    Track track;
};

struct World {
    std::vector<Song> songs;
    std::unordered_map<std::string, int> byPath;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    std::unordered_map<std::string, double> genreIdf;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;
    std::vector<int> heard;
};

std::uint64_t mix(std::uint64_t value)
{
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

double unit(std::uint64_t value)
{
    return static_cast<double>(value >> 11) * 0x1.0p-53;
}

// The standard distributions differ between libraries, so the generator owns its own.
struct Rng {
    std::uint64_t state;
    double uniform()
    {
        state = mix(state);
        return unit(state);
    }
    double normal()
    {
        const double radius = std::sqrt(-2.0 * std::log(1.0 - uniform()));
        return radius * std::cos(6.283185307179586 * uniform());
    }
    int below(int bound) { return std::min(bound - 1, static_cast<int>(uniform() * bound)); }
};

double dot(const Vec &a, const Vec &b)
{
    double sum = 0.0;
    for (int i = 0; i < kLatent; ++i) sum += a[static_cast<std::size_t>(i)] * b[static_cast<std::size_t>(i)];
    return sum;
}

Vec near(Rng &rng, const Vec &center, double spread)
{
    Vec result{};
    double norm = 0.0;
    for (std::size_t i = 0; i < result.size(); ++i) {
        result[i] = center[i] + spread * rng.normal() / std::sqrt(static_cast<double>(kLatent));
        norm += result[i] * result[i];
    }
    norm = std::sqrt(norm);
    for (double &value : result) value /= norm;
    return result;
}

double sigmoid(double value)
{
    return 1.0 / (1.0 + std::exp(-value));
}

int weightedPick(Rng &rng, const std::vector<double> &weights, double total)
{
    double roll = rng.uniform() * total;
    for (std::size_t i = 0; i < weights.size(); ++i) {
        roll -= weights[i];
        if (roll <= 0.0) return static_cast<int>(i);
    }
    return static_cast<int>(weights.size()) - 1;
}

World makeWorld(std::uint64_t seed, const Options &options)
{
    Rng rng{mix(seed)};
    World world;
    std::array<Vec, kParents> parents{};
    for (Vec &parent : parents) parent = near(rng, {}, 1.0);

    struct Style { Vec center{}; int parent = 0; double year = 0, bpm = 0, energy = 0, taste = 0; };
    std::vector<Style> styles(kStyles);
    for (Style &style : styles) {
        style.parent = rng.below(kParents);
        style.center = near(rng, parents[static_cast<std::size_t>(style.parent)], 1.1);
        style.year = 1965.0 + 55.0 * rng.uniform();
        style.bpm = 75.0 + 90.0 * rng.uniform();
        style.energy = 0.2 + 0.65 * rng.uniform();
        style.taste = rng.normal();
    }

    std::array<double, kEmbedding> common{};
    double commonNorm = 0.0;
    for (double &value : common) { value = rng.normal(); commonNorm += value * value; }
    for (double &value : common) value /= std::sqrt(commonNorm);

    std::unordered_map<std::string, int> genreCounts;
    int taggedSongs = 0;
    for (int artist = 0; artist < options.artists; ++artist) {
        const int styleIndex = rng.below(kStyles);
        const Style &style = styles[static_cast<std::size_t>(styleIndex)];
        const Vec artistLatent = near(rng, style.center, 0.55);
        const double artistTaste = 0.7 * style.taste + 0.7 * rng.normal();
        const double artistYear = style.year + 6.0 * rng.normal();
        for (int n = 0; n < options.perArtist; ++n) {
            Song song;
            song.artist = artist;
            song.style = styleIndex;
            song.latent = near(rng, artistLatent, 0.5);
            song.liking = artistTaste + 0.5 * rng.normal();
            song.bpm = std::clamp(style.bpm + 14.0 * rng.normal(), 45.0, 210.0);
            song.energy = std::clamp(style.energy + 0.1 * rng.normal(), 0.0, 1.0);
            const int index = static_cast<int>(world.songs.size());
            const std::string artistName = "artist " + std::to_string(artist);
            const std::string album = "album " + std::to_string(n / 10);
            TrackScorer::Candidate &candidate = song.candidate;
            candidate.path = "/lab/" + std::to_string(artist) + "/" + std::to_string(n) + ".flac";
            candidate.songKey = "song:" + std::to_string(index);
            candidate.artistFolded = artistName;
            candidate.albumKey = artistName + "\n" + album;
            candidate.year = std::clamp(static_cast<int>(std::lround(artistYear)) + n / 10 * 3, 1950, 2028);
            if (rng.uniform() < options.tagged) {
                if (rng.uniform() < 0.8) candidate.genresFolded.push_back("parent " + std::to_string(style.parent));
                const double kind = rng.uniform();
                if (kind < 0.65) candidate.genresFolded.push_back("style " + std::to_string(styleIndex));
                else if (kind < 0.75) candidate.genresFolded.push_back("style " + std::to_string(rng.below(kStyles)));
                if (candidate.genresFolded.empty()) candidate.genresFolded.push_back("parent " + std::to_string(style.parent));
                ++taggedSongs;
                for (const std::string &genre : candidate.genresFolded) ++genreCounts[genre];
            }
            // Draw the embedding for every song so that the analyzed share
            // changes what Radio sees and nothing else about the world.
            std::vector<float> embedding(kEmbedding);
            double norm = 0.0;
            for (std::size_t i = 0; i < kEmbedding; ++i) {
                const double signal = i < kLatent ? song.latent[i] : 0.0;
                const double value = std::sqrt(options.baseline) * common[i]
                    + std::sqrt(1.0 - options.baseline) * (signal + 0.35 * rng.normal() / std::sqrt(kEmbedding));
                embedding[i] = static_cast<float>(value);
                norm += value * value;
            }
            for (float &value : embedding) value = static_cast<float>(value / std::sqrt(norm));
            song.analyzed = rng.uniform() < options.analyzed;
            const bool compared = rng.uniform() < options.compared;
            if (song.analyzed) {
                candidate.contentGroupId = index;
                candidate.tempoBpm = song.bpm;
                candidate.energy = song.energy;
                if (compared) world.embeddings.emplace(index, std::move(embedding));
            }
            song.track.path = candidate.path;
            song.track.title = "song " + std::to_string(index);
            song.track.artistName = song.track.albumArtistName = artistName;
            song.track.albumTitle = album;
            world.byPath.emplace(candidate.path, index);
            world.songs.push_back(std::move(song));
        }
    }
    for (const auto &[genre, count] : genreCounts) {
        world.genreIdf.emplace(genre, std::log(std::max(2.0, static_cast<double>(taggedSongs) / count)));
    }

    // Two years of listening to a third of the library, better-liked songs more often.
    std::vector<double> chance(world.songs.size(), 0.0);
    double total = 0.0;
    for (std::size_t i = 0; i < world.songs.size(); ++i) {
        if (rng.uniform() < 0.35) chance[i] = std::exp(1.2 * world.songs[i].liking);
        total += chance[i];
    }
    for (int play = 0; play < 2500; ++play) {
        const int index = weightedPick(rng, chance, total);
        const Song &song = world.songs[static_cast<std::size_t>(index)];
        TrackScorer::Affinity &affinity = world.affinities[song.candidate.path];
        const std::int64_t at = kNow - static_cast<std::int64_t>(730.0 * rng.uniform() * static_cast<double>(kDay));
        ++affinity.playEvents;
        affinity.lastPlayedAtSecs = std::max(affinity.lastPlayedAtSecs, at);
        if (rng.uniform() < sigmoid(-1.0 - 1.2 * song.liking)) {
            ++affinity.skipped;
        } else {
            ++affinity.finished;
            ++affinity.listenCount;
        }
    }
    for (std::size_t i = 0; i < world.songs.size(); ++i) {
        Song &song = world.songs[i];
        if (!world.affinities.contains(song.candidate.path)) continue;
        world.heard.push_back(static_cast<int>(i));
        if (rng.uniform() < 0.25) {
            const int stars = std::clamp(static_cast<int>(std::lround(3.0 + 1.1 * song.liking + 0.5 * rng.normal())), 1, 5);
            song.candidate.effectiveRating0To100 = stars * 20;
            song.candidate.hasUserRating = true;
        }
    }
    return world;
}

struct Totals {
    int played = 0, skipped = 0, lateSkipped = 0, latePlayed = 0;
    int fresh = 0, freshHeard = 0, analyzed = 0, artists = 0, repeats = 0, repeatSlots = 0, missing = 0;
    double closeness = 0.0, liking = 0.0;
    int longestRun = 0, runs = 0;
    int lowRated = 0;
    int unwantedPlayed = 0, unwantedSkipped = 0;
};

template <class Session>
bool tellSkipped(Session &session, const Track &track)
{
    if constexpr (requires { session.noteSkipped(track); }) {
        session.noteSkipped(track);
        return true;
    }
    return false;
}

// The runtime asks for this where a build has it.
template <class Session>
void letThrottlesGiveWay(Session &session)
{
    if constexpr (requires { session.setThrottlesGiveWay(true); }) session.setThrottlesGiveWay(true);
}

// Gives songs that wait unheard in the queue back to the session.
template <class Session>
void returnPicks(Session &session, const std::vector<std::string> &paths)
{
    if constexpr (requires { session.returnPicks(paths); }) session.returnPicks(paths);
}

Totals playWorld(std::uint64_t seed, World &world, const Options &options)
{
    Totals totals;
    Rng rng{mix(seed ^ 0x5e5510ULL)};
    std::vector<double> seedChance;
    double seedTotal = 0.0;
    for (const int index : world.heard) {
        seedChance.push_back(std::exp(world.songs[static_cast<std::size_t>(index)].liking));
        seedTotal += seedChance.back();
    }
    std::unordered_set<int> previousPicks;
    int previousSeed = -1;
    for (int number = 0; number < options.sessions; ++number) {
        const std::uint64_t sessionSeed = mix(seed * 1000003ULL + static_cast<std::uint64_t>(number));
        // Every other session starts from the previous song again, to see
        // whether Radio repeats itself.
        const int seedIndex = number % 2 == 1 && previousSeed >= 0
            ? previousSeed : world.heard[static_cast<std::size_t>(weightedPick(rng, seedChance, seedTotal))];
        const Song &seedSong = world.songs[static_cast<std::size_t>(seedIndex)];
        // One session a day. What it plays is history for the next one.
        const std::int64_t now = kNow + number * kDay;

        // The pool of the runtime is the neighbourhood of the starting song and
        // a random slice. Closeness stands in for both the neighbour index and
        // the genre lookup.
        std::vector<std::pair<double, int>> ranked;
        for (std::size_t i = 0; i < world.songs.size(); ++i) {
            ranked.emplace_back(dot(world.songs[i].latent, seedSong.latent) + 0.3 * rng.normal(), static_cast<int>(i));
        }
        std::ranges::sort(ranked, std::greater<>());
        const std::size_t nearby = std::min(ranked.size(), static_cast<std::size_t>(options.poolSize * 4 / 5));
        std::vector<TrackScorer::Candidate> pool;
        for (std::size_t i = 0; i < ranked.size(); ++i) {
            const bool slice = i >= nearby
                && rng.uniform() < static_cast<double>(options.poolSize) / 5.0 / static_cast<double>(ranked.size() - nearby);
            if (i < nearby || slice) pool.push_back(world.songs[static_cast<std::size_t>(ranked[i].second)].candidate);
        }

        // In a steered session one nearby kind of music is unwanted today.
        const bool steered = rng.uniform() < options.steered;
        const Vec unwanted = world.songs[static_cast<std::size_t>(ranked[static_cast<std::size_t>(
            rng.below(static_cast<int>(std::min<std::size_t>(ranked.size(), 400))))].second)].latent;

        std::mt19937_64 engine(sessionSeed);
        const auto decay = TrackScorer::defaultSessionDecay();
        std::vector<RadioSession> holder;
        if (options.drift) {
            holder.emplace_back(std::move(pool), world.affinities, world.genreIdf,
                                std::vector<TrackScorer::Candidate>{seedSong.candidate},
                                RadioSession::ContextMode::MovingContext, options.exploration, now, &engine,
                                options.weights, world.embeddings, decay);
        } else {
            holder.emplace_back(std::move(pool), world.affinities, world.genreIdf, seedSong.candidate,
                                options.exploration, now, &engine, options.weights, world.embeddings, decay);
        }
        RadioSession &session = holder.front();
        letThrottlesGiveWay(session);
        session.notePlayed(seedSong.track);

        std::vector<int> queue;
        std::unordered_set<std::string> queued{seedSong.candidate.path};
        const auto refill = [&](int count) {
            for (const Track &pick : session.nextTracks(count, queued, [&](const std::string &path) {
                     return world.songs[static_cast<std::size_t>(world.byPath.at(path))].track;
                 })) {
                queue.push_back(world.byPath.at(pick.path));
                queued.insert(pick.path);
            }
        };
        refill(kBatch - 1);

        std::unordered_set<int> artists;
        std::unordered_set<int> picks;
        std::vector<int> recentArtists{seedSong.artist};
        int run = 0;
        bool redraw = false;
        for (int position = 0; position < options.length; ++position) {
            if (static_cast<int>(queue.size()) - position <= kRefillThreshold) refill(kBatch);
            if (position >= static_cast<int>(queue.size())) {
                totals.missing += options.length - position;
                break;
            }
            const int index = queue[static_cast<std::size_t>(position)];
            const Song &song = world.songs[static_cast<std::size_t>(index)];
            session.notePlayed(song.track);
            if (redraw) {
                // The next song has started before the waiting ones are replaced.
                redraw = false;
                const int waiting = static_cast<int>(queue.size()) - position - 1;
                std::vector<std::string> returned;
                for (int i = 0; i < waiting; ++i) {
                    returned.push_back(world.songs[static_cast<std::size_t>(queue.back())].candidate.path);
                    queued.erase(returned.back());
                    queue.pop_back();
                }
                returnPicks(session, returned);
                refill(std::max(waiting, 1));
            }

            const double closeness = dot(song.latent, seedSong.latent);
            double utility = 0.6 + 2.0 * (closeness - 0.45) / 0.35 * 0.5 + 0.8 * song.liking;
            if (steered) utility -= 2.5 * std::max(0.0, (dot(song.latent, unwanted) - 0.45) / 0.55);
            if (std::ranges::contains(recentArtists, song.artist)) utility -= 0.6;
            const auto history = world.affinities.find(song.candidate.path);
            const bool fresh = history == world.affinities.end();
            if (!fresh && now - history->second.lastPlayedAtSecs < 7 * kDay) utility -= 0.6;
            const bool heard = unit(mix(sessionSeed ^ mix(static_cast<std::uint64_t>(index)))) < sigmoid(utility);
            TrackScorer::Affinity &affinity = world.affinities[song.candidate.path];
            ++affinity.playEvents;
            affinity.lastPlayedAtSecs = now;
            affinity.finished += heard ? 1 : 0;
            affinity.listenCount += heard ? 1 : 0;
            affinity.skipped += heard ? 0 : 1;

            ++totals.played;
            totals.closeness += closeness;
            totals.liking += song.liking;
            totals.analyzed += song.analyzed ? 1 : 0;
            totals.fresh += fresh ? 1 : 0;
            totals.lowRated += song.candidate.hasUserRating && song.candidate.effectiveRating0To100 <= 40 ? 1 : 0;
            totals.freshHeard += fresh && heard ? 1 : 0;
            const bool late = position >= options.length / 2;
            totals.latePlayed += late ? 1 : 0;
            if (steered) ++totals.unwantedPlayed;
            artists.insert(song.artist);
            picks.insert(index);
            recentArtists.push_back(song.artist);
            if (recentArtists.size() > 8) recentArtists.erase(recentArtists.begin());
            if (heard) {
                run = 0;
                continue;
            }
            ++totals.skipped;
            totals.lateSkipped += late ? 1 : 0;
            if (steered) ++totals.unwantedSkipped;
            totals.longestRun = std::max(totals.longestRun, ++run);
            if (run == 3) ++totals.runs;
            redraw = tellSkipped(session, song.track);
        }
        totals.artists += static_cast<int>(artists.size());
        if (number % 2 == 1) {
            for (const int index : picks) totals.repeats += previousPicks.contains(index) ? 1 : 0;
            totals.repeatSlots += static_cast<int>(picks.size());
        }
        previousPicks = std::move(picks);
        previousSeed = seedIndex;
    }
    return totals;
}

double ratio(double part, double whole)
{
    return whole > 0.0 ? part / whole : 0.0;
}

template <class T>
bool number(std::string_view text, T *value)
{
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), *value);
    return error == std::errc{} && end == text.data() + text.size();
}

} // namespace

int main(int argc, char **argv)
{
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        if (argument == "--drift") {
            options.drift = true;
            continue;
        }
        const std::string_view value = i + 1 < argc ? argv[++i] : "";
        bool ok = false;
        if (argument == "--first") ok = number(value, &options.first);
        else if (argument == "--count") ok = number(value, &options.count);
        else if (argument == "--sessions") ok = number(value, &options.sessions);
        else if (argument == "--length") ok = number(value, &options.length);
        else if (argument == "--artists") ok = number(value, &options.artists);
        else if (argument == "--per-artist") ok = number(value, &options.perArtist);
        else if (argument == "--exploration") ok = number(value, &options.exploration);
        else if (argument == "--pool") ok = number(value, &options.poolSize);
        else if (argument == "--analyzed") ok = number(value, &options.analyzed);
        else if (argument == "--compared") ok = number(value, &options.compared);
        else if (argument == "--tagged") ok = number(value, &options.tagged);
        else if (argument == "--baseline") ok = number(value, &options.baseline);
        else if (argument == "--steered") ok = number(value, &options.steered);
        else if (argument == "--weights") {
            std::ifstream file{std::string(value)};
            const std::string json{std::istreambuf_iterator<char>(file), {}};
            std::string error;
            options.weights = TrackScorer::weightsFromJson(json, &error);
            ok = file && error.empty();
        }
        if (!ok || options.artists < 1 || options.perArtist < 1 || options.length < 2) {
            std::fprintf(stderr, "radio_lab: bad argument %s %s\n", argv[i - 1], argv[i]);
            return 2;
        }
    }
    for (int listener = options.first; listener < options.first + options.count; ++listener) {
        World world = makeWorld(static_cast<std::uint64_t>(listener), options);
        const Totals t = playWorld(static_cast<std::uint64_t>(listener), world, options);
        std::printf("{\"listener\":%d,\"skip_rate\":%.5f,\"late_skip_rate\":%.5f,\"unwanted_skip_rate\":%.5f,"
                    "\"three_skips_in_a_row\":%.5f,\"closeness\":%.5f,\"liking\":%.5f,\"new_songs_heard\":%.5f,"
                    "\"analyzed_share\":%.5f,\"artists_per_session\":%.3f,\"repeated_from_last_time\":%.5f,"
                    "\"low_rated_share\":%.5f,\"missing_songs\":%.5f}\n",
                    listener, ratio(t.skipped, t.played), ratio(t.lateSkipped, t.latePlayed),
                    ratio(t.unwantedSkipped, t.unwantedPlayed), ratio(t.runs, options.sessions),
                    ratio(t.closeness, t.played), ratio(t.liking, t.played), ratio(t.freshHeard, t.played),
                    ratio(t.analyzed, t.played), ratio(t.artists, options.sessions), ratio(t.repeats, t.repeatSlots),
                    ratio(t.lowRated, t.played), ratio(t.missing, options.sessions));
        std::fflush(stdout);
    }
    return 0;
}
