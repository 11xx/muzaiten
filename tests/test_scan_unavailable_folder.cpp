#include "test_runtime_ipc_v2_common.h"

#include <taglib/tpropertymap.h>
#include <taglib/wavfile.h>

using namespace ipc_v2_test;

// Scanning several source folders while one of them is not mounted.
class ScanUnavailableFolderTest final {
public:
    NT_SUITE(ScanUnavailableFolderTest)
        NT_CASE(otherFoldersStillReadTheirTags)
        NT_CASE(folderOfAReturnedDriveReadsItsTags)
        NT_CASE(coreReadsTheOtherFoldersToo)
    NT_END_SUITE()

private:
    static bool writeTagged(const std::string &path, const std::string &title)
    {
        if (!mkpath(std::filesystem::path(path).parent_path().string()) || !writeSilentWav(path)) return false;
        TagLib::RIFF::WAV::File file(path.c_str(), false);
        TagLib::PropertyMap tags;
        tags.insert("TITLE", TagLib::String(title, TagLib::String::UTF8));
        file.setProperties(tags);
        return file.save();
    }

    static std::string title(const RuntimeFixture &fx, const std::string &path)
    {
        Database library("scan-unavailable-folder");
        return library.open(joinPath(fx.dataDir, "library.sqlite")) ? library.trackForPath(path).title : std::string{};
    }

    static bool scan(JsonIpcClient &client)
    {
        if (!jBool(client.request("library-scan-start"), "started")) return false;
        return nt::waitFor([&] { return jBool(client.request("library-scan-status"), "idle"); }, 20000);
    }

    void otherFoldersStillReadTheirTags()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        const std::string drive = joinPath(fx.tempDir.pathString(), "drive");
        const std::string added = joinPath(fx.mediaDir, "New/01-file-name.wav");
        const std::string waiting = joinPath(drive, "Album/02-file-name.wav");
        NT_VERIFY(writeTagged(added, "Paper Lantern"));
        NT_VERIFY(writeTagged(waiting, "Harbor Light"));
        {
            // The drive holds a song whose tags were never read.
            Database library("scan-unavailable-folder-seed");
            NT_VERIFY(library.open(joinPath(fx.dataDir, "library.sqlite")));
            ScanRoot root;
            root.name = "Drive";
            root.path = drive;
            NT_VERIFY(library.saveScanRoot(root));
            Track track;
            track.path = waiting;
            track.parentDir = joinPath(drive, "Album");
            track.filename = "02-file-name.wav";
            track.title = "02-file-name";
            track.fileSize = fileSize64(waiting);
            track.fileMtime = fileMtimeSecs(waiting);
            // More songs wait on the drive than one round of tag reading takes.
            std::vector<Track> waitingSongs{track};
            for (int i = 0; i < 600; ++i) {
                Track more = track;
                more.filename = std::to_string(1000 + i) + ".wav";
                more.title = std::to_string(1000 + i);
                more.path = joinPath(track.parentDir, more.filename);
                waitingSongs.push_back(std::move(more));
            }
            NT_VERIFY(library.insertEnumeratedPlaceholders(waitingSongs));
        }
        const std::string unmounted = drive + "-unmounted";
        std::filesystem::rename(drive, unmounted);
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        NT_VERIFY(scan(client));
        NT_COMPARE(title(fx, added), "Paper Lantern");

        std::filesystem::rename(unmounted, drive);
        NT_VERIFY(scan(client));
        NT_COMPARE(title(fx, waiting), "Harbor Light");
    }

    void folderOfAReturnedDriveReadsItsTags()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        const std::string drive = joinPath(fx.tempDir.pathString(), "drive");
        const std::string returned = joinPath(drive, "Album/01-file-name.wav");
        const std::string other = joinPath(drive, "Other/02-file-name.wav");
        NT_VERIFY(writeTagged(returned, "Harbor Light"));
        NT_VERIFY(writeTagged(other, "Paper Lantern"));
        {
            Database library("scan-returned-drive-seed");
            NT_VERIFY(library.open(joinPath(fx.dataDir, "library.sqlite")));
            ScanRoot root;
            root.name = "Drive";
            root.path = drive;
            NT_VERIFY(library.saveScanRoot(root));
            std::vector<Track> waiting;
            for (const std::string &path : {returned, other}) {
                Track track;
                track.path = path;
                track.parentDir = std::filesystem::path(path).parent_path().string();
                track.filename = std::filesystem::path(path).filename().string();
                track.title = "file-name";
                track.fileSize = fileSize64(path);
                track.fileMtime = fileMtimeSecs(path);
                waiting.push_back(std::move(track));
            }
            NT_VERIFY(library.insertEnumeratedPlaceholders(waiting));
        }
        const std::string unmounted = drive + "-unmounted";
        std::filesystem::rename(drive, unmounted);
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(scan(client));

        std::filesystem::rename(unmounted, drive);
        NT_VERIFY(jBool(client.request("files-import-directory", Json{{"directory", joinPath(drive, "Album")}}), "started"));
        NT_TRY_COMPARE_WITH_TIMEOUT(title(fx, returned), std::string("Harbor Light"), 20000);
        NT_VERIFY(nt::waitFor([&] { return jBool(client.request("library-scan-status"), "idle"); }, 20000));
        NT_COMPARE(title(fx, other), "file-name");
    }

    static Json shown(JsonIpcClient &client, const std::string &path)
    {
        for (const auto &row : jArr(client.request("library-tracks"), "tracks"))
            if (jStr(row, "path") == path) return row;
        return Json::object();
    }

    static std::string shownTitle(JsonIpcClient &client, const std::string &path)
    {
        return jStr(shown(client, path), "title");
    }

    void coreReadsTheOtherFoldersToo()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        const std::string drive = joinPath(fx.tempDir.pathString(), "drive");
        const std::string kept = joinPath(drive, "Album/01-kept.wav");
        const std::string waiting = joinPath(drive, "Album/02-file-name.wav");
        const std::string added = joinPath(fx.mediaDir, "New/01-file-name.wav");
        NT_VERIFY(writeTagged(kept, "Harbor Light"));
        {
            Database library("scan-unavailable-folder-core");
            NT_VERIFY(library.open(joinPath(fx.dataDir, "library.sqlite")));
            ScanRoot root;
            root.name = "Drive";
            root.path = drive;
            NT_VERIFY(library.saveScanRoot(root));
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(scan(client));
        NT_COMPARE(shownTitle(client, kept), "Harbor Light");
        NT_VERIFY(jBool(client.request("rate", {{"path", kept}, {"rating", 80}}), "ok"));

        const std::string unmounted = drive + "-unmounted";
        NT_VERIFY(writeTagged(waiting, "Low Water"));
        std::filesystem::rename(drive, unmounted);
        NT_VERIFY(writeTagged(added, "Paper Lantern"));
        NT_VERIFY(scan(client));
        NT_COMPARE(shownTitle(client, added), "Paper Lantern");

        std::filesystem::rename(unmounted, drive);
        NT_VERIFY(scan(client));
        NT_COMPARE(shownTitle(client, waiting), "Low Water");
        NT_COMPARE(shownTitle(client, kept), "Harbor Light");
        NT_COMPARE(jInt(shown(client, kept), "rating"), 80);
    }
};

NT_MAIN(ScanUnavailableFolderTest)
