#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scanner/TagRatingWriter.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// Runs when the writer creates its copy, which is after it opened the song.
std::function<void()> whileStaging;

} // namespace

extern "C" int mkostemps(char *pattern, int suffixLength, int flags)
{
    if (whileStaging) whileStaging();
    using Function = int (*)(char *, int, int);
    static const auto real = reinterpret_cast<Function>(::dlsym(RTLD_NEXT, "mkostemps"));
    return real(pattern, suffixLength, flags);
}

// Runs when the copy gets the permissions of the song, which is after the song was read.
std::function<void()> afterCopying;

extern "C" int fchmod(int fd, mode_t mode) noexcept
{
    if (const auto edit = std::exchange(afterCopying, {})) edit();
    static const auto real = reinterpret_cast<int (*)(int, mode_t)>(::dlsym(RTLD_NEXT, "fchmod"));
    return real(fd, mode);
}

namespace {

using namespace std::string_literals;

std::string big32(std::uint32_t value)
{
    std::string out;
    for (const int shift : {24, 16, 8, 0}) out.push_back(static_cast<char>((value >> shift) & 0xffu));
    return out;
}

std::string little32(std::uint32_t value)
{
    std::string out;
    for (const int shift : {0, 8, 16, 24}) out.push_back(static_cast<char>((value >> shift) & 0xffu));
    return out;
}

// ID3v2.3 frame sizes are plain big-endian integers.
std::string frame(std::string_view id, std::string_view data)
{
    return std::string(id) + big32(static_cast<std::uint32_t>(data.size())) + "\0\0"s + std::string(data);
}

std::string id3v23(std::string_view frames, char flags = 0)
{
    std::string out = "ID3\x03\0"s;
    out.push_back(flags);
    for (const int shift : {21, 14, 7, 0})
        out.push_back(static_cast<char>((frames.size() >> shift) & 0x7fu));
    return out + std::string(frames);
}

// Silent MPEG-1 Layer III frames at 128 kbit/s and 44.1 kHz.
std::string mp3Audio()
{
    std::string out;
    for (int i = 0; i < 8; ++i) out += "\xff\xfb\x90\x64"s + std::string(413, '\0');
    return out;
}

std::string olderFrames()
{
    return frame("TIT2", "\0Amber"s) + frame("TYER", "\0""1998"s) + frame("TDAT", "\0""1204"s)
        + frame("RVAD", "\x03\x10\x01\x02\x03\x04\x05\x06\x07\x08"s)
        + frame("COMM", "\0eng\0first note"s) + frame("COMM", "\0deu\0zweite Notiz"s);
}

} // namespace

class TagRatingWriterTest final {
public:
    NT_SUITE(TagRatingWriterTest)
        NT_CASE(mp3KeepsItsVersionAndOtherFrames)
        NT_CASE(unusualMp3HeaderKeepsItsVersion)
        NT_CASE(flacKeepsCommentSpellingAndOrder)
        NT_CASE(matchingRatingLeavesTheFileAlone)
        NT_CASE(replacedFileIsNotReportedAsRated)
        NT_CASE(editDuringTheCopyIsKept)
    NT_END_SUITE()

    void mp3KeepsItsVersionAndOtherFrames()
    {
        const std::string frames = olderFrames();
        const std::string audio = mp3Audio();
        const std::string rating = frame("TXXX", "\0RATING\0""80\0"s);
        const std::string spare(40, '\0');
        NT_VERIFY(dir.writeFile("older.mp3", id3v23(frames + std::string(rating.size(), '\0') + spare) + audio));

        const auto written = TagRatingWriter().writeRating(path("older.mp3"), 80);
        NT_COMPARE(written.error, std::string());

        NT_VERIFY(dir.readFile("older.mp3") == id3v23(frames + rating + spare) + audio);
    }

    void unusualMp3HeaderKeepsItsVersion()
    {
        const std::string audio = mp3Audio();
        // The experimental flag is outside what the direct edit accepts.
        NT_VERIFY(dir.writeFile("flagged.mp3", id3v23(frame("TIT2", "\0Amber"s), 0x20) + audio));

        NT_VERIFY(TagRatingWriter().writeRating(path("flagged.mp3"), 40).ok);

        const std::string after = dir.readFile("flagged.mp3").value_or("");
        NT_VERIFY(after.starts_with("ID3\x03"));
        // Nothing follows the audio, such as an ID3v1 tag.
        NT_VERIFY(after.ends_with(audio));
    }

    void flacKeepsCommentSpellingAndOrder()
    {
        const auto comments = [](std::initializer_list<std::string_view> entries) {
            std::string out = little32(7) + "encoder" + little32(static_cast<std::uint32_t>(entries.size()));
            for (const auto entry : entries) out += little32(static_cast<std::uint32_t>(entry.size())) + std::string(entry);
            return out;
        };
        const auto flac = [](const std::string &comment) {
            std::string info(34, '\0');
            info[0] = info[2] = 16; // 4096-sample blocks
            info[10] = 0x0a;        // 44.1 kHz, two channels, 16 bits
            info[11] = static_cast<char>(0xc4);
            info[12] = 0x42;
            info[13] = static_cast<char>(0xf0);
            return "fLaC"s + big32(34) + info + big32(0x84000000u | static_cast<std::uint32_t>(comment.size()))
                + comment + "\xff\xf8\xc9\x18"s + std::string(200, '\x5a');
        };
        NT_VERIFY(dir.writeFile("song.flac", flac(comments({"title=Amber", "Artist=Quill", "ALBUM=Tide"}))));

        const auto written = TagRatingWriter().writeRating(path("song.flac"), 100);
        NT_COMPARE(written.error, std::string());

        NT_VERIFY(dir.readFile("song.flac")
            == flac(comments({"title=Amber", "Artist=Quill", "ALBUM=Tide", "RATING=100"})));
    }

    void matchingRatingLeavesTheFileAlone()
    {
        NT_VERIFY(dir.writeFile("rated.mp3",
            id3v23(frame("TXXX", "\0RATING\0""80\0"s)) + mp3Audio()));
        const auto before = std::filesystem::last_write_time(path("rated.mp3"));
        struct stat info {};
        NT_COMPARE(::stat(path("rated.mp3").c_str(), &info), 0);
        const auto inode = info.st_ino;

        NT_VERIFY(TagRatingWriter().writeRating(path("rated.mp3"), 80).ok);

        NT_COMPARE(::stat(path("rated.mp3").c_str(), &info), 0);
        NT_VERIFY(info.st_ino == inode);
        NT_VERIFY(std::filesystem::last_write_time(path("rated.mp3")) == before);
    }

    void replacedFileIsNotReportedAsRated()
    {
        NT_VERIFY(dir.writeFile("swapped.mp3", id3v23(frame("TXXX", "\0RATING\0""80\0"s)) + mp3Audio()));
        NT_VERIFY(dir.writeFile("new.mp3", id3v23(frame("TXXX", "\0RATING\0""20\0"s)) + mp3Audio()));

        whileStaging = [this] { std::filesystem::rename(path("new.mp3"), path("swapped.mp3")); };
        const auto written = TagRatingWriter().writeRating(path("swapped.mp3"), 80);
        whileStaging = {};

        NT_VERIFY(!written.ok);
        NT_COMPARE(written.error, std::string("File changed during rating write"));
    }

    void editDuringTheCopyIsKept()
    {
        const auto song = [](std::string_view title) {
            return id3v23(frame("TIT2", "\0"s + std::string(title))) + mp3Audio();
        };
        const std::string name = path("edited.mp3");
        struct stat before {};
        // A tag editor that corrects a title of the same length and restores the time.
        const auto correctTitle = [&] {
            const std::string text = song("Amber");
            const int fd = ::open(name.c_str(), O_WRONLY | O_CLOEXEC);
            NT_COMPARE(::pwrite(fd, text.data(), text.size(), 0), static_cast<ssize_t>(text.size()));
            const timespec times[2] = {before.st_atim, before.st_mtim};
            NT_COMPARE(::futimens(fd, times), 0);
            ::close(fd);
        };
        const auto closeToOthers = [&] { NT_COMPARE(::chmod(name.c_str(), 0600), 0); };

        for (const std::function<void()> &edit : {std::function<void()>(correctTitle), std::function<void()>(closeToOthers)}) {
            NT_VERIFY(dir.writeFile("edited.mp3", song("Ember")));
            NT_COMPARE(::chmod(name.c_str(), 0644), 0);
            NT_COMPARE(::stat(name.c_str(), &before), 0);
            afterCopying = edit;
            const auto written = TagRatingWriter().writeRating(name, 80);
            NT_VERIFY(!written.ok);
            NT_COMPARE(written.error, std::string("File changed during rating write"));
            struct stat after {};
            NT_COMPARE(::stat(name.c_str(), &after), 0);
            NT_VERIFY(after.st_ino == before.st_ino);
        }
    }

private:
    std::string path(std::string_view name) const { return (dir.path() / name).string(); }

    nt::TempDir dir;
};

NT_MAIN(TagRatingWriterTest)
