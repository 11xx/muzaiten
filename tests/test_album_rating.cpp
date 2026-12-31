// Rating an album on Core storage, through the real runtime.

#include "test_runtime_ipc_v2_common.h"

#include <filesystem>
#include <map>
#include <string>

using namespace ipc_v2_test;

namespace {

using Tags = std::map<std::string, std::string>;
constexpr auto releaseCode = "2f1b2c3d-1111-4222-8333-444455556666";

// A short silent WAV with exactly these tags. The seed keeps the audio apart.
bool writeSong(const std::string &path, const Tags &tags, int seed)
{
    if (!writeTaggedWav(path, "x", "x", "x", "x", "2000", "1", 1500 + seed * 10, static_cast<std::uint8_t>(1 + seed % 250)))
        return false;
    TagLib::FileRef ref(path.c_str(), false);
    if (ref.isNull()) return false;
    TagLib::PropertyMap properties;
    for (const auto &[key, value] : tags) {
        properties.insert(TagLib::String(key, TagLib::String::UTF8), TagLib::String(value, TagLib::String::UTF8));
    }
    ref.file()->setProperties(properties);
    return ref.file()->save();
}

// A song of Silver Road by Velmor.
Tags song(const std::string &title, const std::string &number, const Tags &changes = {})
{
    Tags tags{{"TITLE", title}, {"ARTIST", "Velmor"}, {"ALBUMARTIST", "Velmor"}, {"ALBUM", "Silver Road"},
              {"DATE", "2001"}, {"TRACKNUMBER", number}, {"DISCNUMBER", "1"}};
    for (const auto &[key, value] : changes) tags[key] = value;
    return tags;
}

class Library {
public:
    Library()
    {
        NT_VERIFY(fx.seedCore(true));
    }

    std::string path(const std::string &name) const { return joinPath(fx.mediaDir, name); }

    void add(const std::string &name, const Tags &tags) { NT_VERIFY(writeSong(path(name), tags, ++seed)); }

    void start()
    {
        NT_VERIFY(fx.start(true));
        NT_VERIFY(client.connectTo(fx.socketPath));
        // The scan at startup has an outcome of its own, so wait for it first.
        NT_VERIFY(nt::waitFor([&] { return !jBool(status(), std::string("scanning")); }, 15000));
        scan();
    }

    void scan()
    {
        NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("started")));
        NT_VERIFY(nt::waitFor([&] {
            const auto now = status();
            return asObj(jVal(now, std::string("last_outcome"))).size() > 0 && jBool(now, std::string("idle"))
                && jInt(now, std::string("scan_pending_fill_count"), -1) == 0;
        }, 15000));
    }

    std::vector<Json> albums(const std::string &title = "Silver Road", const std::string &sort = "title")
    {
        const Json reply = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}}, {std::string("sort"), sort}, {std::string("dir"), std::string("desc")},
            {std::string("offset"), 0}, {std::string("limit"), 100}});
        NT_VERIFY2(jBool(reply, std::string("ok")), std::string(jDump(reply)).c_str());
        std::vector<Json> found;
        for (const auto &item : jArr(reply, std::string("albums"))) {
            if (title.empty() || jStr(asObj(item), std::string("title")) == title) found.push_back(asObj(item));
        }
        return found;
    }

    // The rating given to the only album with this title, or -1.
    std::int64_t rating(const std::string &title = "Silver Road")
    {
        const auto found = albums(title);
        NT_COMPARE(found.size(), std::size_t{1});
        return ratingOf(found.front());
    }

    static std::int64_t ratingOf(const Json &album)
    {
        return jBool(album, std::string("has_user_rating")) ? jInt(album, std::string("effective_rating")) : -1;
    }

    // Rates by the names that the desktop shows, with the key of one album if given.
    void rate(int rating, const std::string &key = {}, const std::string &title = "Silver Road")
    {
        Json request{{std::string("album_artist"), std::string("Velmor")}, {std::string("album_title"), title}};
        if (!key.empty()) request["release"] = key;
        if (rating < 0) request["clear"] = true;
        else request["rating"] = rating;
        const Json reply = client.request(std::string("rate-album"), request);
        NT_VERIFY2(jBool(reply, std::string("ok")), std::string(jDump(reply)).c_str());
    }

    RuntimeFixture fx;
    JsonIpcClient client;

private:
    Json status() { return client.request(std::string("library-scan-status")); }
    int seed = 0;
};

} // namespace

class TestAlbumRating final {
public:
    NT_SUITE(TestAlbumRating)
        NT_CASE(albumWithoutAnIdentifier)
        NT_CASE(albumWithAnIdentifier)
        NT_CASE(ratingFollowsChangedTags)
        NT_CASE(ratingOutlivesSongs)
        NT_CASE(ratingFollowsARenamedFolder)
        NT_CASE(anotherAlbumInTheSamePlaceStartsUnrated)
        NT_CASE(newestRatingCountsWhenAlbumsJoin)
        NT_CASE(albumsWithTheSameNames)
        NT_CASE(sortsByTheGivenRating)
        NT_CASE(unknownAlbum)
    NT_END_SUITE()

    static void rateAndClear(const Tags &changes)
    {
        Library library;
        library.add("S/1.wav", song("One", "1", changes));
        library.add("S/2.wav", song("Two", "2", changes));
        library.start();
        NT_COMPARE(library.rating(), std::int64_t{-1});
        library.rate(70);
        NT_COMPARE(library.rating(), std::int64_t{70});
        library.rate(40);
        NT_COMPARE(library.rating(), std::int64_t{40});
        library.rate(-1);
        NT_COMPARE(library.rating(), std::int64_t{-1});
        library.scan();
        NT_COMPARE(library.rating(), std::int64_t{-1});
    }

    void albumWithoutAnIdentifier() { rateAndClear({}); }
    void albumWithAnIdentifier() { rateAndClear({{"MUSICBRAINZ_ALBUMID", releaseCode}}); }

    void ratingFollowsChangedTags()
    {
        Library library;
        library.add("S/1.wav", song("One", "1"));
        library.add("S/2.wav", song("Two", "2"));
        library.start();
        library.rate(70);
        const auto before = jStr(library.albums().front(), std::string("selection_key"));
        library.add("S/1.wav", song("One", "1", {{"MUSICBRAINZ_ALBUMID", releaseCode}, {"DATE", "2002"}}));
        library.add("S/2.wav", song("Two", "2", {{"MUSICBRAINZ_ALBUMID", releaseCode}, {"DATE", "2002"}}));
        library.scan();
        NT_VERIFY(jStr(library.albums().front(), std::string("selection_key")) != before);
        NT_COMPARE(library.rating(), std::int64_t{70});
        // A desktop that still holds the earlier key reaches the album by its names.
        library.rate(90, before);
        NT_COMPARE(library.rating(), std::int64_t{90});
    }

    void ratingOutlivesSongs()
    {
        Library library;
        library.add("S/1.wav", song("One", "1"));
        library.add("S/2.wav", song("Two", "2"));
        library.start();
        library.rate(70);
        library.add("S/3.wav", song("Three", "3"));
        std::filesystem::remove(library.path("S/1.wav"));
        library.scan();
        NT_COMPARE(library.rating(), std::int64_t{70});
    }

    void ratingFollowsARenamedFolder()
    {
        Library library;
        library.add("S/1.wav", song("One", "1"));
        library.add("S/2.wav", song("Two", "2"));
        library.start();
        library.rate(70);
        std::filesystem::rename(library.path("S"), library.path("T"));
        library.scan();
        NT_COMPARE(library.rating(), std::int64_t{70});
        library.rate(40);
        std::filesystem::rename(library.path("T"), library.path("U"));
        library.scan();
        NT_COMPARE(library.rating(), std::int64_t{40});
        library.rate(-1);
        std::filesystem::rename(library.path("U"), library.path("V"));
        library.scan();
        NT_COMPARE(library.rating(), std::int64_t{-1});
    }

    void anotherAlbumInTheSamePlaceStartsUnrated()
    {
        Library library;
        library.add("S/1.wav", song("One", "1"));
        library.start();
        library.rate(70);
        std::filesystem::remove(library.path("S/1.wav"));
        library.add("S/1.wav", song("Three", "1", {{"ALBUM", "Another Road"}}));
        library.scan();
        NT_COMPARE(library.rating("Another Road"), std::int64_t{-1});
    }

    void newestRatingCountsWhenAlbumsJoin()
    {
        Library library;
        library.add("S/1.wav", song("One", "1"));
        library.add("S/2.wav", song("Two", "2", {{"ALBUMARTIST", "Seltas"}}));
        library.start();
        const auto apart = library.albums();
        NT_COMPARE(apart.size(), std::size_t{2});
        const auto key = [&](std::size_t album) { return jStr(apart[album], std::string("selection_key")); };
        library.rate(90, key(1));
        library.rate(30, key(0));
        library.add("S/2.wav", song("Two", "2"));
        library.scan();
        NT_COMPARE(library.rating(), std::int64_t{30});
    }

    void albumsWithTheSameNames()
    {
        Library library;
        library.add("A/1.wav", song("One", "1"));
        library.add("B/1.wav", song("One", "1"));
        library.start();
        const auto key = jStr(library.albums().front(), std::string("selection_key"));
        library.rate(80, key);
        for (const auto &album : library.albums())
            NT_COMPARE(Library::ratingOf(album), std::int64_t{jStr(album, std::string("selection_key")) == key ? 80 : -1});
        library.rate(50);
        for (const auto &album : library.albums()) NT_COMPARE(Library::ratingOf(album), std::int64_t{50});
    }

    void sortsByTheGivenRating()
    {
        Library library;
        library.add("S/1.wav", song("One", "1"));
        library.add("T/1.wav", song("Two", "1", {{"ALBUM", "Another Road"}}));
        library.start();
        const auto best = [&] { return jStr(library.albums({}, "rating").front(), std::string("title")); };
        library.rate(90);
        library.rate(80, {}, "Another Road");
        NT_COMPARE(best(), std::string("Silver Road"));
        library.rate(70);
        NT_COMPARE(best(), std::string("Another Road"));
    }

    void unknownAlbum()
    {
        Library library;
        library.start();
        const Json reply = library.client.request(std::string("rate-album"), {{std::string("album_artist"), std::string("Nobody")},
            {std::string("album_title"), std::string("Nothing")}, {std::string("rating"), 50}});
        NT_VERIFY(!jBool(reply, std::string("ok")));
    }
};

NT_MAIN(TestAlbumRating)
