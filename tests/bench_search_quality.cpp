// How often search puts the wanted song first. Built by default, deliberately
// absent from CTest.
// Usage: bench_search_quality [--tracks N] [--queries N] [--seed S] [--misses KIND]
//
// The catalogue and every query are generated from the seed. Names are invented
// and title words follow a skewed distribution, so many titles share a word and
// one title often begins with another. Each query kind takes a song from the
// catalogue and writes down what somebody looking for it might type. The answer
// counts as right when any copy of that song (or, for the artist and album
// kinds, any song of that artist or album) has the wanted place.

#include "search/ResultRanker.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

constexpr const char *kWords[] = {
    "love", "night", "you", "me", "time", "heart", "blue", "home", "day", "light", "one", "river", "fire",
    "rain", "dream", "road", "sun", "moon", "world", "life", "down", "girl", "boy", "song", "baby", "stone",
    "gold", "summer", "dance", "star", "black", "red", "white", "city", "eyes", "wind", "water", "again",
    "never", "always", "alone", "away", "back", "run", "fall", "rise", "burn", "blood", "bone", "ghost",
    "shadow", "silver", "winter", "morning", "sunday", "street", "train", "highway", "garden", "ocean",
    "island", "mountain", "valley", "thunder", "lightning", "electric", "machine", "signal", "horizon",
    "mirror", "window", "paper", "glass", "velvet", "sugar", "honey", "poison", "angel", "devil", "heaven",
    "holy", "prayer", "church", "crown", "king", "queen", "soldier", "stranger", "lover", "sister", "brother",
    "mother", "father", "children", "radio", "television", "telephone", "letter", "number", "seven", "thousand",
    "hundred", "forever", "tomorrow", "yesterday", "midnight", "afternoon", "september", "december", "harvest",
    "wild", "gentle", "broken", "golden", "hollow", "silent", "distant", "crooked", "restless", "beautiful",
    "strange", "simple", "common", "perfect", "falling", "running", "burning", "waiting", "breathing",
    "sleeping", "dancing", "dreaming", "lovers", "hearts", "rivers", "stones", "bones", "ghosts", "shadows",
    "lonely", "lovely", "loving", "nightfall", "daylight", "moonlight", "sunlight", "starlight", "sunrise",
    "heartache", "heartbeat", "homeward", "waterfall", "fireworks", "firefly", "railroad", "roadside",
    "satellite", "gravity", "electricity", "atmosphere", "chemistry", "geometry", "architecture", "cathedral",
    "carousel", "labyrinth", "kaleidoscope", "constellation", "avalanche", "hurricane", "tornado", "wilderness",
};
constexpr const char *kSmall[] = {"the", "a", "in", "of", "on", "my", "to", "and", "for", "with"};
constexpr const char *kPunctuated[] = {
    "don't", "can't", "won't", "it's", "i'm", "let's", "ain't", "she's", "rock-a-bye", "good-bye", "o'clock",
    "r.s.v.p.", "s.o.s.", "24/7", "re-entry", "what's", "you're", "we'll",
};
constexpr const char *kSyllables[] = {
    "vel", "mor", "ka", "dra", "nic", "tor", "is", "ban", "sel", "ru", "vik", "o", "len", "tas", "qui", "pra",
    "dun", "wes", "hol", "fen", "ga", "rith", "zan", "eb", "lor", "mi", "sha", "cor", "ald", "bry", "tem", "nu",
};

struct Rng {
    std::uint64_t state;
    // splitmix64, so that a seed gives the same catalogue with every standard library.
    std::uint64_t next()
    {
        std::uint64_t z = state += 0x9E3779B97F4A7C15ull;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    std::size_t below(std::size_t n) { return static_cast<std::size_t>(next() % n); }
    bool chance(int percent) { return below(100) < static_cast<std::size_t>(percent); }
    // Smaller numbers are more likely, roughly as words are in titles.
    std::size_t skewed(std::size_t n)
    {
        const double u = static_cast<double>(next() >> 11) * 0x1.0p-53;
        return std::min(n - 1, static_cast<std::size_t>(static_cast<double>(n) * u * u * u));
    }
};

struct Song {
    std::string title, artist, album;
};

std::string capitalized(std::string text)
{
    if (!text.empty() && text[0] >= 'a' && text[0] <= 'z') text[0] = static_cast<char>(text[0] - 'a' + 'A');
    return text;
}

std::string joined(const std::vector<std::string> &words)
{
    std::string out;
    for (const std::string &word : words) {
        if (!out.empty()) out.push_back(' ');
        out += word;
    }
    return out;
}

std::vector<std::string> wordsOf(std::string_view text)
{
    std::vector<std::string> out;
    std::string word;
    for (const char c : text) {
        if (c == ' ') {
            if (!word.empty()) out.push_back(std::exchange(word, {}));
        } else if (c != '(' && c != ')') {
            word.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
        }
    }
    if (!word.empty()) out.push_back(word);
    return out;
}

std::string lowered(std::string_view text) { return joined(wordsOf(text)); }

std::string phrase(Rng &rng, std::size_t length, bool punctuated)
{
    std::vector<std::string> words;
    for (std::size_t i = 0; i < length; ++i) {
        if (length > 2 && i > 0 && i + 1 < length && rng.chance(45)) {
            words.emplace_back(kSmall[rng.below(std::size(kSmall))]);
        } else if (punctuated && i == 0) {
            words.push_back(capitalized(kPunctuated[rng.below(std::size(kPunctuated))]));
        } else {
            words.push_back(capitalized(kWords[rng.skewed(std::size(kWords))]));
        }
    }
    return joined(words);
}

std::string inventedName(Rng &rng)
{
    std::string name;
    for (std::size_t i = 0, count = 2 + rng.below(2); i < count; ++i) name += kSyllables[rng.below(std::size(kSyllables))];
    return capitalized(name);
}

std::string artistName(Rng &rng)
{
    switch (rng.below(10)) {
    case 0: return "The " + inventedName(rng) + "s";
    case 1: return inventedName(rng) + " & " + inventedName(rng);
    case 2: return capitalized(kWords[rng.skewed(std::size(kWords))]) + ' ' + capitalized(kWords[rng.below(std::size(kWords))]);
    case 3: return inventedName(rng);
    default: return inventedName(rng) + ' ' + inventedName(rng);
    }
}

struct Catalogue {
    std::vector<Song> songs;
    std::vector<Search::SearchRecord> records;
};

Catalogue generate(std::uint64_t seed, std::size_t tracks)
{
    Rng rng{seed};
    Catalogue out;
    std::vector<std::string> artists(std::max<std::size_t>(20, tracks / 40));
    for (std::string &artist : artists) artist = artistName(rng);
    const auto add = [&](const Song &song, int number, bool lossless) {
        Search::SearchRecord record;
        record.title = song.title;
        record.artistName = record.albumArtistName = song.artist;
        record.albumTitle = song.album;
        record.trackNumber = number;
        record.discNumber = 1;
        record.codec = lossless ? "flac" : "mp3";
        record.bitDepth = lossless ? 16 : 0;
        record.sampleRateHz = 44'100;
        record.bitrateKbps = lossless ? 900 : 256;
        record.channels = 2;
        record.durationMs = 180'000 + static_cast<std::int64_t>(rng.below(120'000));
        record.filename = (number < 10 ? "0" : "") + std::to_string(number) + ' ' + song.title + '.' + record.codec;
        record.path = "/music/" + song.artist + '/' + song.album + '/' + record.filename;
        out.songs.push_back(song);
        out.records.push_back(std::move(record));
    };
    while (out.records.size() < tracks) {
        const std::string &artist = artists[rng.skewed(artists.size())];
        const std::string album = phrase(rng, 1 + rng.below(3), false);
        const bool lossless = rng.chance(60);
        for (int number = 1; number <= 12 && out.records.size() < tracks; ++number) {
            std::string title = phrase(rng, 1 + rng.below(4), rng.chance(8));
            if (rng.chance(6)) title += " (Live)";
            const Song song{title, artist, album};
            add(song, number, lossless);
            if (rng.chance(3)) add({title, artist, "Best of " + artist}, number, !lossless);
        }
    }
    Search::foldRecordBatch(out.records);
    return out;
}

enum class Slip { Replaced, Dropped, Doubled, Swapped };

// One slip inside the longest word, never in its first letter.
std::string withSlip(Rng &rng, std::string_view text, Slip slip)
{
    std::vector<std::string> words = wordsOf(text);
    auto word = std::ranges::max_element(words, {}, &std::string::size);
    if (word == words.end() || word->size() < 5) return {};
    const std::size_t at = 1 + rng.below(word->size() - 2);
    switch (slip) {
    case Slip::Replaced: {
        const char was = (*word)[at];
        (*word)[at] = static_cast<char>('a' + (was - 'a' + 1 + static_cast<int>(rng.below(24)) + 26) % 26);
        break;
    }
    case Slip::Dropped: word->erase(at, 1); break;
    case Slip::Doubled: word->insert(at, 1, (*word)[at]); break;
    case Slip::Swapped:
        if ((*word)[at] == (*word)[at + 1]) return {};
        std::swap((*word)[at], (*word)[at + 1]);
        break;
    }
    return joined(words);
}

enum class Wanted { Song, Artist, Album };

struct Kind {
    const char *name;
    const char *example;
    Wanted wanted;
    // Empty when the song has nothing for this kind of query.
    std::function<std::string(Rng &, const Song &)> query;
};

std::string withoutPunctuation(std::string_view text)
{
    std::string out;
    for (const char c : lowered(text)) {
        if (c == ' ' || c == '&' || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out.push_back(c);
    }
    return out;
}

std::vector<Kind> kinds()
{
    const auto slipped = [](Slip slip) {
        return [slip](Rng &rng, const Song &song) {
            const std::string title = withSlip(rng, song.title, slip);
            return title.empty() ? title : title + ' ' + lowered(song.artist);
        };
    };
    return {
        {"title", "river", Wanted::Song, [](Rng &, const Song &song) { return lowered(song.title); }},
        {"artist", "velmor kadra", Wanted::Artist, [](Rng &, const Song &song) { return lowered(song.artist); }},
        {"album", "silver road", Wanted::Album, [](Rng &, const Song &song) { return lowered(song.album); }},
        {"title-artist", "river velmor kadra", Wanted::Song,
         [](Rng &, const Song &song) { return lowered(song.title) + ' ' + lowered(song.artist); }},
        {"any-order", "kadra river velmor", Wanted::Song,
         [](Rng &rng, const Song &song) {
             std::vector<std::string> words = wordsOf(song.title + ' ' + song.artist);
             for (std::size_t i = words.size(); i > 1; --i) std::swap(words[i - 1], words[rng.below(i)]);
             return joined(words);
         }},
        {"beginnings", "riv vel kad", Wanted::Song,
         [](Rng &, const Song &song) {
             std::vector<std::string> words = wordsOf(song.title + ' ' + song.artist);
             for (std::string &word : words) word.resize(std::min<std::size_t>(word.size(), 3));
             return joined(words);
         }},
        {"replaced", "rivxr velmor kadra", Wanted::Song, slipped(Slip::Replaced)},
        {"dropped", "rivr velmor kadra", Wanted::Song, slipped(Slip::Dropped)},
        {"doubled", "rivver velmor kadra", Wanted::Song, slipped(Slip::Doubled)},
        {"swapped", "rievr velmor kadra", Wanted::Song, slipped(Slip::Swapped)},
        {"artist-slip", "velmro kadra", Wanted::Artist,
         [](Rng &rng, const Song &song) { return withSlip(rng, song.artist, static_cast<Slip>(rng.below(4))); }},
        {"punctuation", "dont river velmor", Wanted::Song,
         [](Rng &, const Song &song) {
             const std::string plain = withoutPunctuation(song.title);
             return plain == lowered(song.title) ? std::string{} : plain + ' ' + lowered(song.artist);
         }},
        {"ampersand", "velmor and kadra", Wanted::Artist,
         [](Rng &, const Song &song) {
             std::string artist = lowered(song.artist);
             const std::size_t at = artist.find('&');
             return at == std::string::npos ? std::string{} : artist.replace(at, 1, "and");
         }},
    };
}

bool isWanted(Wanted wanted, const Song &song, const Search::SearchRecord &found, bool titleAlone)
{
    switch (wanted) {
    case Wanted::Artist: return found.artistName == song.artist;
    case Wanted::Album: return found.albumTitle == song.album;
    case Wanted::Song: return found.title == song.title && (titleAlone || found.artistName == song.artist);
    }
    return false;
}

template <typename Number>
bool parsed(std::string_view text, Number &out)
{
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return error == std::errc{} && end == text.data() + text.size() && out > 0;
}

} // namespace

int main(int argc, char **argv)
{
    std::size_t tracks = 30'000;
    std::size_t queries = 300;
    std::uint64_t seed = 1;
    std::string_view misses;
    for (int i = 1; i < argc; i += 2) {
        const std::string_view option = argv[i];
        const std::string_view value = i + 1 < argc ? argv[i + 1] : "";
        if (option == "--misses" && !value.empty()) misses = value;
        else if (!((option == "--tracks" && parsed(value, tracks)) || (option == "--queries" && parsed(value, queries))
                   || (option == "--seed" && parsed(value, seed)))) {
            std::fprintf(stderr, "usage: bench_search_quality [--tracks N] [--queries N] [--seed S] [--misses KIND]\n");
            return 2;
        }
    }

    Catalogue catalogue = generate(seed, tracks);
    Search::SearchIndex index;
    index.build(std::move(catalogue.records));
    Search::ResultRanker ranker;
    ranker.setConfig(Search::RankConfig::defaultConfig());

    std::printf("%zu songs, seed %llu\n", catalogue.songs.size(), static_cast<unsigned long long>(seed));
    std::printf("%-13s %-22s %8s %8s %8s %9s %9s\n", "query", "example", "first", "in ten", "none", "median", "p95");
    std::size_t kindNumber = 0;
    for (const Kind &kind : kinds()) {
        // Its own stream, so that a new kind leaves the queries of the others alone.
        Rng rng{seed * 1'000'003 + ++kindNumber};
        std::size_t asked = 0, first = 0, inTen = 0, none = 0;
        std::vector<double> times;
        for (std::size_t attempt = 0; asked < queries && attempt < queries * 200; ++attempt) {
            const Song &song = catalogue.songs[rng.below(catalogue.songs.size())];
            const std::string text = kind.query(rng, song);
            if (text.empty()) continue;
            ++asked;
            const auto start = Clock::now();
            std::vector<Search::ScoredResult> results = index.match(Search::SearchQuery::parse(text), false);
            ranker.sort(results);
            times.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
            const bool titleAlone = std::string_view(kind.name) == "title";
            const auto at = std::ranges::find_if(results, [&](const Search::ScoredResult &result) {
                return isWanted(kind.wanted, song, result.rec, titleAlone);
            });
            const std::size_t place = static_cast<std::size_t>(at - results.begin());
            const bool found = at != results.end();
            first += found && place == 0;
            inTen += found && place < 10;
            none += results.empty();
            if (misses == kind.name && !(found && place == 0)) {
                std::printf("  %s: wanted \"%s\" by %s, got \"%s\" by %s\n", text.c_str(), song.title.c_str(),
                            song.artist.c_str(), results.empty() ? "nothing" : results.front().rec.title.c_str(),
                            results.empty() ? "nobody" : results.front().rec.artistName.c_str());
            }
        }
        if (asked == 0) continue;
        std::ranges::sort(times);
        const auto share = [asked](std::size_t count) {
            return 100.0 * static_cast<double>(count) / static_cast<double>(asked);
        };
        std::printf("%-13s %-22s %7.1f%% %7.1f%% %7.1f%% %6.2f ms %6.2f ms\n", kind.name, kind.example, share(first),
                    share(inTen), share(none), times[times.size() / 2], times[(times.size() - 1) * 95 / 100]);
    }
    return 0;
}
