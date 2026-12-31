// How scanned files become albums on Core storage, through the real runtime.

#include "test_runtime_ipc_v2_common.h"

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace ipc_v2_test;

namespace {

using Tags = std::map<std::string, std::string>;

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

struct ShownAlbum {
    std::string title, artist, date;
    int tracks = 0;
    auto operator<=>(const ShownAlbum &) const = default;
};

} // namespace

class TestAlbumGrouping final {
public:
    NT_SUITE(TestAlbumGrouping)
        NT_CASE(joinsTheDiscFoldersOfAnAlbum)
        NT_CASE(keepsDiscsApartWhenTheTagsDisagree)
        NT_CASE(joinsACompilationWithoutAnAlbumArtist)
        NT_CASE(keepsAGuestInTheAlbum)
        NT_CASE(toleratesDifferentDatesAndLabels)
        NT_CASE(keepsDifferentAlbumsApart)
        NT_CASE(keepsUntitledSongsWithTheirArtist)
    NT_END_SUITE()

    // Scans songs into a new Core library and returns its albums.
    static std::vector<ShownAlbum> albumsOf(const std::vector<std::pair<std::string, Tags>> &songs)
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedCore(true));
        int seed = 0;
        for (const auto &[path, tags] : songs) NT_VERIFY(writeSong(joinPath(fx.mediaDir, path), tags, ++seed));
        NT_VERIFY(fx.start(true));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        // The scan at startup has an outcome of its own, so ask for one and wait for that.
        const auto status = [&] { return client.request(std::string("library-scan-status")); };
        NT_VERIFY(nt::waitFor([&] { return !jBool(status(), std::string("scanning")); }, 15000));
        NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("started")));
        NT_VERIFY(nt::waitFor([&] {
            const auto now = status();
            const auto outcome = asObj(jVal(now, std::string("last_outcome")));
            return outcome.size() > 0 && jBool(now, std::string("idle"))
                && jInt(now, std::string("scan_pending_fill_count"), -1) == 0;
        }, 15000));
        const Json reply = client.request(std::string("library-albums"), {
            {std::string("artist"), std::string{}}, {std::string("sort"), std::string("title")},
            {std::string("dir"), std::string("asc")}, {std::string("offset"), 0}, {std::string("limit"), 100}});
        NT_VERIFY2(jBool(reply, std::string("ok")), std::string(jDump(reply)).c_str());
        std::vector<ShownAlbum> out;
        for (const auto &item : jArr(reply, std::string("albums"))) {
            const Json album = asObj(item);
            if (jStr(album, std::string("title")).starts_with("Album ")) continue; // the fixture has two
            out.push_back({jStr(album, std::string("title")), jStr(album, std::string("album_artist")),
                           jStr(album, std::string("date")), static_cast<int>(jInt(album, std::string("track_count")))});
        }
        std::ranges::sort(out);
        return out;
    }

    // A song of Silver Road by Velmor. An empty value removes a tag.
    static Tags song(const std::string &title, const std::string &number, const Tags &changes = {})
    {
        Tags tags{{"TITLE", title}, {"ARTIST", "Velmor"}, {"ALBUMARTIST", "Velmor"}, {"ALBUM", "Silver Road"},
                  {"DATE", "2001"}, {"TRACKNUMBER", number}, {"DISCNUMBER", "1"}};
        for (const auto &[key, value] : changes) {
            if (value.empty()) tags.erase(key);
            else tags[key] = value;
        }
        return tags;
    }

    using Albums = std::vector<ShownAlbum>;

    void joinsTheDiscFoldersOfAnAlbum()
    {
        const Albums joined{{"Silver Road", "Velmor", "2001", 3}};
        NT_VERIFY(albumsOf({{"Velmor/Silver Road/CD1/1.wav", song("One", "1")},
                            {"Velmor/Silver Road/CD1/2.wav", song("Two", "2")},
                            {"Velmor/Silver Road/CD2/1.wav", song("Three", "1", {{"DISCNUMBER", "2"}})}}) == joined);
        // Folders beside each other, and a release that MusicBrainz knows.
        const std::string release = "2f1b2c3d-1111-4222-8333-444455556666";
        NT_VERIFY(albumsOf({{"Silver Road (Disc 1)/1.wav", song("One", "1", {{"MUSICBRAINZ_ALBUMID", release}})},
                            {"Silver Road (Disc 1)/2.wav", song("Two", "2", {{"MUSICBRAINZ_ALBUMID", release}})},
                            {"Silver Road (Disc 2)/1.wav", song("Three", "1", {{"DISCNUMBER", "2"}, {"MUSICBRAINZ_ALBUMID", release}})}}) == joined);
    }

    void keepsDiscsApartWhenTheTagsDisagree()
    {
        // Both folders claim disc 1, so their songs would mix.
        NT_COMPARE(albumsOf({{"S/CD1/1.wav", song("One", "1")}, {"S/CD2/1.wav", song("Two", "1")}}).size(), std::size_t{2});
        // "Discovery 2" is not a disc folder.
        NT_COMPARE(albumsOf({{"S/Discovery 1/1.wav", song("One", "1")},
                             {"S/Discovery 2/1.wav", song("Two", "1", {{"DISCNUMBER", "2"}})}}).size(), std::size_t{2});
    }

    void joinsACompilationWithoutAnAlbumArtist()
    {
        const auto by = [](const std::string &artist) { return Tags{{"ARTIST", artist}, {"ALBUMARTIST", ""}}; };
        NT_VERIFY(albumsOf({{"C/1.wav", song("One", "1", by("Velmor"))}, {"C/2.wav", song("Two", "2", by("Seltas"))},
                            {"C/3.wav", song("Three", "3", by("Orun"))}})
                  == (Albums{{"Silver Road", "Various Artists", "2001", 3}}));
    }

    void keepsAGuestInTheAlbum()
    {
        const auto by = [](const std::string &artist) { return Tags{{"ARTIST", artist}, {"ALBUMARTIST", ""}}; };
        NT_VERIFY(albumsOf({{"C/1.wav", song("One", "1", by("Velmor feat. Seltas"))}, {"C/2.wav", song("Two", "2", by("Velmor"))}})
                  == (Albums{{"Silver Road", "Velmor", "2001", 2}}));
    }

    void toleratesDifferentDatesAndLabels()
    {
        NT_VERIFY(albumsOf({{"C/1.wav", song("One", "1", {{"DATE", "1973-04-01"}})}, {"C/2.wav", song("Two", "2", {{"DATE", "1971"}})},
                            {"C/3.wav", song("Three", "3", {{"DATE", "1972"}, {"LABEL", "Harvest"}})}})
                  == (Albums{{"Silver Road", "Velmor", "1973-04-01", 3}}));
    }

    void keepsDifferentAlbumsApart()
    {
        // The same title by two album artists, two editions with their own
        // identifiers in one folder, and one album in two unrelated folders.
        NT_COMPARE(albumsOf({{"C/1.wav", song("One", "1")}, {"C/2.wav", song("Two", "2", {{"ALBUMARTIST", "Seltas"}})}}).size(),
                   std::size_t{2});
        NT_COMPARE(albumsOf({{"C/1.wav", song("One", "1", {{"MUSICBRAINZ_ALBUMID", "2f1b2c3d-1111-4222-8333-444455556666"}})},
                             {"C/2.wav", song("Two", "2", {{"MUSICBRAINZ_ALBUMID", "3f1b2c3d-1111-4222-8333-444455556666"}})}}).size(),
                   std::size_t{2});
        NT_COMPARE(albumsOf({{"FLAC/1.wav", song("One", "1")}, {"MP3/1.wav", song("One", "1")}}).size(), std::size_t{2});
    }

    void keepsUntitledSongsWithTheirArtist()
    {
        const auto loose = [](const std::string &artist) { return Tags{{"ARTIST", artist}, {"ALBUMARTIST", ""}, {"ALBUM", ""}}; };
        NT_VERIFY(std::ranges::none_of(albumsOf({{"D/1.wav", song("One", "1", loose("Velmor"))},
                                                 {"D/2.wav", song("Two", "2", loose("Seltas"))}}),
                                       [](const ShownAlbum &album) { return album.artist == "Various Artists"; }));
    }
};

NT_MAIN(TestAlbumGrouping)
