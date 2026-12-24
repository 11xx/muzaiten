#include "NativeTest.h"
#include "features/SongIdentity.h"
#include "native/Utf8.h"

#include <algorithm>
#include <string>
#include <vector>

class SongIdentityTest final {
public:
    NT_SUITE(SongIdentityTest)
        NT_CASE(contentGroupBeatsMbidInequality)
        NT_CASE(mbidEqualityMerges)
        NT_CASE(foldedFallbackMergesMbidlessRows)
        NT_CASE(disjointRowsStayDisjoint)
        NT_CASE(closedFeatureStoreShapeMatchesOldKeys)
        NT_CASE(narrowTraversalMatchesFullResolution)
        NT_CASE(canonicalRecordingUnifiesDistinctTitlesAndContentGroups)
        NT_CASE(untaggedTracksStayDistinct)
    NT_END_SUITE()

    void contentGroupBeatsMbidInequality();
    void mbidEqualityMerges();
    void foldedFallbackMergesMbidlessRows();
    void disjointRowsStayDisjoint();
    void closedFeatureStoreShapeMatchesOldKeys();
    void narrowTraversalMatchesFullResolution();
    void canonicalRecordingUnifiesDistinctTitlesAndContentGroups();
    void untaggedTracksStayDistinct();
};

void SongIdentityTest::contentGroupBeatsMbidInequality()
{
    const auto keys = SongIdentity::resolvedSongKeys({
        {"/a.flac", "Artist", "Song", "mbid-a", 42},
        {"/b.flac", "Different", "Tags", "mbid-b", 42},
    });
    NT_COMPARE(keys.at("/a.flac"), std::string("cg:42"));
    NT_COMPARE(keys.at("/b.flac"), std::string("cg:42"));
}

void SongIdentityTest::mbidEqualityMerges()
{
    const auto keys = SongIdentity::resolvedSongKeys({
        {"/a.flac", "Artist", "Song", "same", -1},
        {"/b.flac", "Other", "Title", "same", -1},
    });
    NT_COMPARE(keys.at("/a.flac"), std::string("mbid:same"));
    NT_COMPARE(keys.at("/b.flac"), std::string("mbid:same"));
}

void SongIdentityTest::foldedFallbackMergesMbidlessRows()
{
    const auto keys = SongIdentity::resolvedSongKeys({
        {"/a.flac", " Artist ", "Song", {}, -1},
        {"/b.flac", "artist", " song ", {}, -1},
    });
    NT_COMPARE(keys.at("/a.flac"), std::string("at:artist\nsong"));
    NT_COMPARE(keys.at("/b.flac"), std::string("at:artist\nsong"));
}

void SongIdentityTest::disjointRowsStayDisjoint()
{
    const auto keys = SongIdentity::resolvedSongKeys({
        {"/a.flac", "Artist", "Song A", {}, -1},
        {"/b.flac", "Artist", "Song B", {}, -1},
    });
    NT_VERIFY(keys.at("/a.flac") != keys.at("/b.flac"));
}

void SongIdentityTest::closedFeatureStoreShapeMatchesOldKeys()
{
    const auto keys = SongIdentity::resolvedSongKeys({
        {"/a.flac", "Artist", "Song", "mbid-a", -1},
        {"/b.flac", "Artist", "Song", "mbid-b", -1},
        {"/c.flac", "Artist", "Song", {}, -1},
    });
    NT_COMPARE(keys.at("/a.flac"), std::string("mbid:mbid-a"));
    NT_COMPARE(keys.at("/b.flac"), std::string("mbid:mbid-b"));
    NT_COMPARE(keys.at("/c.flac"), std::string("at:artist\nsong"));
}

void SongIdentityTest::narrowTraversalMatchesFullResolution()
{
    const std::vector<SongIdentity::TrackIdentity> tracks{
        // Same MBID despite different titles; the second row also bridges into
        // a content group, making the component transitive rather than a
        // one-shot union of the target's own keys.
        {"/mbid-a.flac", "Artist A", "Title A", "shared-mbid", -1},
        {"/mbid-b.flac", "Artist B", "Different title", "shared-mbid", 42},
        {"/group-c.flac", "Artist C", "Third title", "other-mbid", 42},
        // Equal titles alone do not merge different artists.
        {"/same-title-a.flac", "Alpha", "Same title", {}, -1},
        {"/same-title-b.flac", "Beta", "Same title", {}, -1},
        // Folded artist/title fallback still merges MBID-less copies.
        {"/folded-a.flac", " Folded  Artist ", " Song ", {}, -1},
        {"/folded-b.flac", "folded artist", "song", {}, -1},
        {"/singleton.flac", "Solo", "Only", {}, -1},
    };

    const auto fullKeys = SongIdentity::resolvedSongKeys(tracks);
    const auto fullPaths = [&fullKeys](const std::string &targetPath) {
        std::vector<std::string> paths;
        const std::string key = fullKeys.at(targetPath);
        for (const auto &[p, k] : fullKeys) {
            if (k == key) {
                paths.push_back(p);
            }
        }
        std::sort(paths.begin(), paths.end(), [](const std::string &a, const std::string &b) {
            return muzaiten::native::toLowerUnicode(a) < muzaiten::native::toLowerUnicode(b);
        });
        return paths;
    };

    for (const SongIdentity::TrackIdentity &track : tracks) {
        NT_COMPARE(SongIdentity::pathsConnectedToTrack(tracks, track.path), fullPaths(track.path));
    }
}

void SongIdentityTest::canonicalRecordingUnifiesDistinctTitlesAndContentGroups()
{
    const std::vector<SongIdentity::TrackIdentity> tracks{
        // Two remasters with different titles/MBIDs linked via MDM SameAs canonical recording.
        {"/orig.flac", "Artist A", "Chorus", "mbid-orig", 7, "recording_canon_1"},
        {"/remaster.flac", "Artist A", "Chorus (2024 Remaster)", "mbid-remaster", -1, "recording_canon_1"},
        // Another pair sharing canonicalRecording without any contentGroupId or MBID.
        {"/live-a.flac", "Artist B", "Live Cut A", {}, -1, "recording_canon_2"},
        {"/live-b.flac", "Artist B", "Live Cut B", {}, -1, "recording_canon_2"},
        // Unrelated track with its own distinct canonical recording.
        {"/other.flac", "Artist C", "Other", {}, -1, "recording_canon_3"},
    };

    const auto keys = SongIdentity::resolvedSongKeys(tracks);
    NT_COMPARE(keys.at("/orig.flac"), std::string("cg:7"));
    NT_COMPARE(keys.at("/remaster.flac"), std::string("cg:7"));
    NT_COMPARE(keys.at("/live-a.flac"), keys.at("/live-b.flac"));
    NT_VERIFY(keys.at("/other.flac") != keys.at("/orig.flac"));
    NT_VERIFY(keys.at("/other.flac") != keys.at("/live-a.flac"));

    NT_COMPARE(SongIdentity::pathsConnectedToTrack(tracks, "/remaster.flac"),
        (std::vector<std::string>{"/orig.flac", "/remaster.flac"}));
    NT_COMPARE(SongIdentity::pathsConnectedToTrack(tracks, "/live-b.flac"),
        (std::vector<std::string>{"/live-a.flac", "/live-b.flac"}));
}

void SongIdentityTest::untaggedTracksStayDistinct()
{
    const std::vector<SongIdentity::TrackIdentity> tracks{
        {"/untagged-1.flac", {}, {}, {}, -1},
        {"/untagged-2.flac", "   ", "\t", {}, -1},
        {"/tagged.flac", "Artist", "Title", {}, -1},
    };
    const auto keys = SongIdentity::resolvedSongKeys(tracks);
    NT_VERIFY(keys.at("/untagged-1.flac") != keys.at("/untagged-2.flac"));
    NT_COMPARE(SongIdentity::pathsConnectedToTrack(tracks, "/untagged-1.flac"),
        (std::vector<std::string>{"/untagged-1.flac"}));
    NT_COMPARE(SongIdentity::pathsConnectedToTrack(tracks, "/untagged-2.flac"),
        (std::vector<std::string>{"/untagged-2.flac"}));
}

NT_MAIN(SongIdentityTest)
