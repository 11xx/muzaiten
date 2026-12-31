#include "app/AppPaths.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/Cbor.h"
#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/HistoryFilterIndex.h"
#include "runtime/LibraryReader.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

class StoreFixtureFile {
public:
    static StoreFile make(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

using muzaiten::native::containsCaseInsensitive;
using muzaiten::native::Json;

struct Text {
    std::string title, artist, album;
};

const std::vector<Text> texts{
    {"Hello", "World", "First Album"},
    {"Caf\xC3\xA9 del Mar", "Jos\xC3\xA9 Padilla", "Ibiza"},
    {"CAFE\xCC\x81 Noir", "Someone", ""},
    {"\xD0\x9C\xD1\x83\xD0\xB7\xD1\x8B\xD0\xBA\xD0\xB0", "\xD0\x9A\xD0\xB8\xD0\xBD\xD0\xBE", "46"},
    {"STRASSE", "Stra\xC3\x9F" "e", "Weg"},
    {"Song", "Band", "Song"},
    {"HELLO again", "world", "hello"},
};

const std::vector<std::string> needles{
    "hello", "HELLO", "o", "caf\xC3\xA9", "CAFE\xCC\x81", "cafe", "\xD0\xBC\xD1\x83\xD0\xB7",
    "\xD0\x9A\xD0\x98\xD0\x9D\xD0\x9E", "strasse", "stra\xC3\x9F" "e", "46", "song", "absent",
    // Text that exists only across two fields.
    "helloworld", "hello world", "songband", "bandsong",
    // The Kelvin sign folds to an ASCII letter.
    "\xE2\x84\xAA",
};

bool scanMatches(const Text &text, const std::string &needle)
{
    return containsCaseInsensitive(text.title, needle) || containsCaseInsensitive(text.artist, needle)
        || containsCaseInsensitive(text.album, needle);
}

std::pair<int, int> sliceOf(int total, int offset, int limit)
{
    const int start = std::clamp(offset, 0, total);
    return {start, limit <= 0 ? total : start + std::min(total - start, limit)};
}

std::string describe(const ListenHistoryStore::HistoryRow &row)
{
    std::string text = std::to_string(row.id) + '|' + row.listenId + '|' + std::to_string(row.listenedAtSecs) + '|'
        + row.track.title + '|' + row.track.artistName + '|' + row.track.albumTitle;
    for (const auto &delivery : row.deliveries) text += '|' + delivery.destinationId + (delivery.sent ? "+" : "-");
    return text;
}

// Compares every needle and page with a scan of the hydrated history. Returns
// the first difference, or an empty string.
std::string compareWithScan(LibraryReader::Stores &stores)
{
    constexpr std::array<std::pair<int, int>, 5> pages{{{0, 0}, {0, 2}, {1, 1}, {1, 100}, {100, 5}}};
    const auto all = stores.historyRows(0, 0);
    if (all.empty()) return "the fixture has no listens";
    for (const auto &needle : needles) {
        std::vector<std::string> expected;
        for (const auto &row : all) {
            if (scanMatches({row.track.title, row.track.artistName, row.track.albumTitle}, needle))
                expected.push_back(describe(row));
        }
        for (const auto &[offset, limit] : pages) {
            const auto page = stores.filteredHistory(needle, [offset = offset, limit = limit](int total) {
                return sliceOf(total, offset, limit);
            });
            if (!page) return "no answer for " + needle;
            if (page->total != static_cast<int>(expected.size())) return "wrong total for " + needle;
            const auto [start, end] = sliceOf(page->total, offset, limit);
            if (page->rows.size() != static_cast<std::size_t>(end - start)) return "wrong page size for " + needle;
            for (int i = start; i < end; ++i) {
                if (describe(page->rows[static_cast<std::size_t>(i - start)]) != expected[static_cast<std::size_t>(i)])
                    return "wrong row for " + needle;
            }
        }
    }
    return {};
}

int countMatches(LibraryReader::Stores &stores, const std::string &needle)
{
    const auto page = stores.filteredHistory(needle, [](int total) { return sliceOf(total, 0, 1); });
    return page ? page->total : -1;
}

template <typename Work>
auto readNow(LibraryReader &reader, Work work)
{
    using T = std::invoke_result_t<Work, LibraryReader::Stores &>;
    std::optional<Async::Result<T>> result;
    muzaiten::native::AliveGuard context;
    reader.read(context.token(), 1, std::move(work),
        [&result](Async::Result<T> value) { result = std::move(value); });
    (void)nt::waitFor([&] { return result.has_value(); }, 10000);
    return result ? std::move(result->value) : std::optional<T>{};
}

void stopReader(LibraryReader &reader)
{
    bool stopped = false;
    auto connection = reader.stopped.connectScoped([&] { stopped = true; });
    reader.stop();
    (void)nt::waitFor([&] { return stopped; }, 5000);
}

muzaiten::musicdata::Bytes listenTime(std::uint64_t utcMs)
{
    using namespace muzaiten::musicdata;
    Value::Map at;
    at.emplace_back(Value{std::string("anchor")}, Value{std::string("start")});
    at.emplace_back(Value{std::string("precision")}, Value{std::string("second")});
    at.emplace_back(Value{std::string("utc")}, Value{utcMs});
    return encodeRecord(Value{std::move(at)});
}

} // namespace

class TestHistoryFilterIndex final {
public:
    NT_SUITE(TestHistoryFilterIndex)
        NT_CASE(matchesTheFieldScan)
        NT_CASE(refusesTheFieldSeparator)
        NT_CASE(legacyHistoryMatchesTheScan)
        NT_CASE(selectedHistoryMatchesTheScan)
    NT_END_SUITE()

    void matchesTheFieldScan()
    {
        HistoryFilterIndex index;
        for (std::size_t i = 0; i < texts.size(); ++i)
            index.add(static_cast<std::int64_t>(i) + 10, texts[i].title, texts[i].artist, texts[i].album);
        index.finish({}, std::nullopt);
        for (const auto &needle : needles) {
            std::vector<std::int64_t> expected;
            for (std::size_t i = 0; i < texts.size(); ++i) {
                if (scanMatches(texts[i], needle)) expected.push_back(static_cast<std::int64_t>(i) + 10);
            }
            const auto found = index.matches(needle);
            NT_VERIFY2(found.has_value(), needle);
            NT_VERIFY2(*found == expected, needle);
        }
    }

    void refusesTheFieldSeparator()
    {
        HistoryFilterIndex index;
        index.add(1, "a", "b", "");
        index.finish({}, std::nullopt);
        NT_VERIFY(index.matches("ab").has_value());
        NT_VERIFY(index.matches("ab")->empty());
        NT_VERIFY(!index.matches("a\xff" "b").has_value());
        NT_VERIFY(HistoryFilterIndex().matches("a")->empty());
    }

    void legacyHistoryMatchesTheScan()
    {
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        const std::string libraryPath = temp.filePathString("library.sqlite");
        const std::string historyPath = temp.filePathString("history.sqlite");
        {
            Database library("history-filter-library");
            NT_VERIFY(library.open(libraryPath));
        }
        ListenHistoryStore writer(historyPath);
        NT_VERIFY(writer.isOpen());
        const auto record = [&](const Text &text, std::int64_t at) {
            Track track;
            track.path = "/music/a.flac";
            track.title = text.title;
            track.artistName = text.artist;
            track.albumTitle = text.album;
            NT_VERIFY(writer.recordListen(track, at, {ListenHistoryStore::LastFm}) > 0);
        };
        // Two listens share each second, so the id decides their order.
        for (std::size_t i = 0; i < texts.size(); ++i) record(texts[i], 1000 + static_cast<std::int64_t>(i / 2));

        LibraryReader::Paths paths{StoreFixtureFile::make(libraryPath), {}, StoreFixtureFile::make(historyPath), {}};
        LibraryReader reader(std::move(paths));
        const auto closeReader = nt::makeScopeGuard([&] { stopReader(reader); });
        checkCancelledBuild(reader);
        checkBothLanes(reader);
        NT_COMPARE(matchCount(reader, "arrival"), 0);

        record({"New Arrival", "Later", "Hello"}, 900);
        NT_COMPARE(matchCount(reader, "arrival"), 1);
        checkBothLanes(reader);

        reader.releaseIdleMemory();
        checkBothLanes(reader);
    }

    void selectedHistoryMatchesTheScan()
    {
        using namespace muzaiten::domain;
        namespace md = muzaiten::musicdata;
        nt::TempDir temp;
        NT_VERIFY(temp.isValid());
        AppPaths::Profile profile;
        profile.root = temp.pathString();
        profile.data = temp.filePathString("data");
        profile.state = temp.filePathString("state");
        profile.cache = temp.filePathString("cache");
        profile.config = temp.filePathString("config");
        NT_VERIFY(temp.mkpath("data"));
        NT_VERIFY(temp.mkpath("state"));
        NT_VERIFY(temp.mkpath("cache"));
        NT_VERIFY(temp.mkpath("config"));
        const std::string libraryPath = temp.filePathString("library.sqlite");
        {
            Database library("history-filter-selected-library");
            NT_VERIFY(library.open(libraryPath));
        }

        const auto historyPath = HistoryPath::checked(profile, GenerationId::mint());
        NT_VERIFY2(historyPath.has_value(), historyPath ? "" : historyPath.error().detail);
        bool ready = false;
        bool opened = false;
        DomainCoordinator coordinator(*historyPath, DomainOpen::InitializePair, [&](CoreResult<void> result) {
            ready = true;
            opened = result.has_value();
        });
        const auto closeCoordinator = nt::makeScopeGuard([&] {
            bool closed = false;
            coordinator.close([&] { closed = true; });
            (void)nt::waitFor([&] { return closed; }, 10000);
        });
        NT_VERIFY(nt::waitFor([&] { return ready; }, 10000));
        NT_VERIFY(opened);

        const auto recordListen = [&](ListenCommand listen) {
            bool done = false;
            std::string error;
            const auto sent = coordinator.submit(coordinator.aliveToken(), std::move(listen),
                [&](CoreResult<NativeListenOutcome> result) {
                    done = true;
                    if (!result) error = result.error().detail.empty() ? "listen refused" : result.error().detail;
                });
            NT_VERIFY(sent.has_value());
            NT_VERIFY(nt::waitFor([&] { return done; }, 10000));
            NT_VERIFY2(error.empty(), error);
        };
        const auto namedListen = [&](const Text &text, std::uint64_t atMs, bool withSnapshot) {
            md::Value::Map display;
            if (!text.album.empty()) display.emplace_back(md::Value{std::string("album")}, md::Value{text.album});
            display.emplace_back(md::Value{std::string("artist")}, md::Value{text.artist});
            display.emplace_back(md::Value{std::string("title")}, md::Value{text.title});
            ListenCommand listen;
            listen.id = md::TypeId::mint("listen").format();
            listen.at = listenTime(atMs);
            listen.display = md::encodeRecord(md::Value{std::move(display)});
            if (withSnapshot)
                listen.snapshot = Json{{"title", text.title}, {"artist", text.artist}, {"album", text.album}}.dump();
            recordListen(std::move(listen));
        };
        for (std::size_t i = 0; i < texts.size(); ++i) {
            const auto at = 1700000000000ULL + static_cast<std::uint64_t>(i / 2) * 1000ULL;
            namedListen(texts[i], at, i % 2 == 0);
        }

        // A listen without its own title shows the recording's title from Core.
        const auto installation = [&] {
            const auto core = CoreStore::open(historyPath->corePath());
            return core ? core->installation() : std::unexpected(core.error());
        }();
        NT_VERIFY(installation.has_value());
        const std::string recording = md::TypeId::mint("recording").format();
        AdmitCatalogue admit;
        admit.origin = installation->writerOrigin;
        admit.records.push_back(CatalogueItem{md::RecordKind::Recording,
            md::buildTwinRecord(Json{{"id", recording}, {"title", "Catalogue Hello"}}.dump() + '\n')});
        bool admitted = false;
        bool accepted = false;
        const auto sent = coordinator.submit(coordinator.aliveToken(),
            CoreCommand{md::TypeId::mint("cmd").format(), std::move(admit), {}},
            [&](CoreResult<CoreCommandOutcome> result) {
                admitted = true;
                accepted = result.has_value();
            });
        NT_VERIFY(sent.has_value());
        NT_VERIFY(nt::waitFor([&] { return admitted; }, 10000));
        NT_VERIFY(accepted);
        ListenCommand untitled;
        untitled.id = md::TypeId::mint("listen").format();
        untitled.recording = recording;
        untitled.at = listenTime(1700000500000ULL);
        recordListen(std::move(untitled));

        LibraryReader::Paths paths{StoreFixtureFile::make(libraryPath), {}, {}, {}};
        paths.selectedHistory = std::make_shared<const HistoryPath>(*historyPath);
        LibraryReader reader(std::move(paths));
        const auto closeReader = nt::makeScopeGuard([&] { stopReader(reader); });
        checkCancelledBuild(reader);
        checkBothLanes(reader);
        NT_COMPARE(matchCount(reader, "catalogue hello"), 1);
        NT_COMPARE(matchCount(reader, "arrival"), 0);

        namedListen({"New Arrival", "Later", "Hello"}, 1690000000000ULL, true);
        NT_COMPARE(matchCount(reader, "arrival"), 1);
        checkBothLanes(reader);

        reader.releaseIdleMemory();
        checkBothLanes(reader);

        // An export streams the same listens, times and titles.
        std::vector<std::string> streamed;
        const auto visited = LibraryReader::visitListens(*historyPath, [&](const ListenHistoryStore::HistoryRow &row) {
            streamed.push_back(describe(row));
            return true;
        });
        NT_VERIFY2(visited.has_value(), visited ? "" : visited.error());
        const auto shown = readNow(reader, [](LibraryReader::Stores &stores) {
            std::vector<std::string> all;
            for (const auto &row : stores.historyRows(0, 0)) all.push_back(describe(row));
            return all;
        });
        NT_VERIFY(shown.has_value());
        NT_VERIFY(!shown->empty());
        NT_COMPARE(streamed, *shown);
    }

private:
    static int matchCount(LibraryReader &reader, const std::string &needle)
    {
        const auto count = readNow(reader,
            [needle](LibraryReader::Stores &stores) { return countMatches(stores, needle); });
        return count.value_or(-2);
    }

    // Consecutive reads alternate between the reader's two worker lanes.
    static void checkBothLanes(LibraryReader &reader)
    {
        for (int lane = 0; lane < 2; ++lane) {
            const auto difference = readNow(reader,
                [](LibraryReader::Stores &stores) { return compareWithScan(stores); });
            NT_VERIFY(difference.has_value());
            NT_VERIFY2(difference->empty(), *difference);
        }
    }

    // Requires that the reader holds no index yet.
    static void checkCancelledBuild(LibraryReader &reader)
    {
        const auto cancelled = readNow(reader, [](LibraryReader::Stores &stores) {
            auto stopped = stores;
            stopped.cancelled = [] { return true; };
            try {
                (void)countMatches(stopped, "hello");
            } catch (const AsyncStoreRejection &rejection) {
                return rejection.error().kind == Async::ErrorKind::Cancelled;
            }
            return false;
        });
        NT_VERIFY(cancelled.has_value());
        NT_VERIFY(*cancelled);
    }
};

NT_MAIN(TestHistoryFilterIndex)
