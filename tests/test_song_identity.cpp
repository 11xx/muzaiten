#include "features/SongIdentity.h"

#include <QTest>

class SongIdentityTest final : public QObject {
    Q_OBJECT

private slots:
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
    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys({
        {QStringLiteral("/a.flac"), QStringLiteral("Artist"), QStringLiteral("Song"), QStringLiteral("mbid-a"), 42},
        {QStringLiteral("/b.flac"), QStringLiteral("Different"), QStringLiteral("Tags"), QStringLiteral("mbid-b"), 42},
    });
    QCOMPARE(keys.value(QStringLiteral("/a.flac")), QStringLiteral("cg:42"));
    QCOMPARE(keys.value(QStringLiteral("/b.flac")), QStringLiteral("cg:42"));
}

void SongIdentityTest::mbidEqualityMerges()
{
    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys({
        {QStringLiteral("/a.flac"), QStringLiteral("Artist"), QStringLiteral("Song"), QStringLiteral("same"), -1},
        {QStringLiteral("/b.flac"), QStringLiteral("Other"), QStringLiteral("Title"), QStringLiteral("same"), -1},
    });
    QCOMPARE(keys.value(QStringLiteral("/a.flac")), QStringLiteral("mbid:same"));
    QCOMPARE(keys.value(QStringLiteral("/b.flac")), QStringLiteral("mbid:same"));
}

void SongIdentityTest::foldedFallbackMergesMbidlessRows()
{
    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys({
        {QStringLiteral("/a.flac"), QStringLiteral(" Artist "), QStringLiteral("Song"), {}, -1},
        {QStringLiteral("/b.flac"), QStringLiteral("artist"), QStringLiteral(" song "), {}, -1},
    });
    QCOMPARE(keys.value(QStringLiteral("/a.flac")), QStringLiteral("at:artist\nsong"));
    QCOMPARE(keys.value(QStringLiteral("/b.flac")), QStringLiteral("at:artist\nsong"));
}

void SongIdentityTest::disjointRowsStayDisjoint()
{
    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys({
        {QStringLiteral("/a.flac"), QStringLiteral("Artist"), QStringLiteral("Song A"), {}, -1},
        {QStringLiteral("/b.flac"), QStringLiteral("Artist"), QStringLiteral("Song B"), {}, -1},
    });
    QVERIFY(keys.value(QStringLiteral("/a.flac")) != keys.value(QStringLiteral("/b.flac")));
}

void SongIdentityTest::closedFeatureStoreShapeMatchesOldKeys()
{
    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys({
        {QStringLiteral("/a.flac"), QStringLiteral("Artist"), QStringLiteral("Song"), QStringLiteral("mbid-a"), -1},
        {QStringLiteral("/b.flac"), QStringLiteral("Artist"), QStringLiteral("Song"), QStringLiteral("mbid-b"), -1},
        {QStringLiteral("/c.flac"), QStringLiteral("Artist"), QStringLiteral("Song"), {}, -1},
    });
    QCOMPARE(keys.value(QStringLiteral("/a.flac")), QStringLiteral("mbid:mbid-a"));
    QCOMPARE(keys.value(QStringLiteral("/b.flac")), QStringLiteral("mbid:mbid-b"));
    QCOMPARE(keys.value(QStringLiteral("/c.flac")), QStringLiteral("at:artist\nsong"));
}

void SongIdentityTest::narrowTraversalMatchesFullResolution()
{
    const QList<SongIdentity::TrackIdentity> tracks{
        // Same MBID despite different titles; the second row also bridges into
        // a content group, making the component transitive rather than a
        // one-shot union of the target's own keys.
        {QStringLiteral("/mbid-a.flac"), QStringLiteral("Artist A"), QStringLiteral("Title A"),
         QStringLiteral("shared-mbid"), -1},
        {QStringLiteral("/mbid-b.flac"), QStringLiteral("Artist B"), QStringLiteral("Different title"),
         QStringLiteral("shared-mbid"), 42},
        {QStringLiteral("/group-c.flac"), QStringLiteral("Artist C"), QStringLiteral("Third title"),
         QStringLiteral("other-mbid"), 42},
        // Equal titles alone do not merge different artists.
        {QStringLiteral("/same-title-a.flac"), QStringLiteral("Alpha"), QStringLiteral("Same title"), {}, -1},
        {QStringLiteral("/same-title-b.flac"), QStringLiteral("Beta"), QStringLiteral("Same title"), {}, -1},
        // Folded artist/title fallback still merges MBID-less copies.
        {QStringLiteral("/folded-a.flac"), QStringLiteral(" Folded  Artist "), QStringLiteral(" Song "), {}, -1},
        {QStringLiteral("/folded-b.flac"), QStringLiteral("folded artist"), QStringLiteral("song"), {}, -1},
        {QStringLiteral("/singleton.flac"), QStringLiteral("Solo"), QStringLiteral("Only"), {}, -1},
    };

    const QHash<QString, QString> fullKeys = SongIdentity::resolvedSongKeys(tracks);
    const auto fullPaths = [&fullKeys](const QString &targetPath) {
        QStringList paths;
        const QString key = fullKeys.value(targetPath);
        for (auto it = fullKeys.cbegin(); it != fullKeys.cend(); ++it) {
            if (it.value() == key) {
                paths.push_back(it.key());
            }
        }
        paths.sort(Qt::CaseInsensitive);
        return paths;
    };

    for (const SongIdentity::TrackIdentity &track : tracks) {
        QCOMPARE(SongIdentity::pathsConnectedToTrack(tracks, track.path), fullPaths(track.path));
    }
}

void SongIdentityTest::canonicalRecordingUnifiesDistinctTitlesAndContentGroups()
{
    const QList<SongIdentity::TrackIdentity> tracks{
        // Two remasters with different titles/MBIDs linked via MDM SameAs canonical recording.
        {QStringLiteral("/orig.flac"), QStringLiteral("Artist A"), QStringLiteral("Chorus"),
         QStringLiteral("mbid-orig"), 7, QStringLiteral("recording_canon_1")},
        {QStringLiteral("/remaster.flac"), QStringLiteral("Artist A"), QStringLiteral("Chorus (2024 Remaster)"),
         QStringLiteral("mbid-remaster"), -1, QStringLiteral("recording_canon_1")},
        // Another pair sharing canonicalRecording without any contentGroupId or MBID.
        {QStringLiteral("/live-a.flac"), QStringLiteral("Artist B"), QStringLiteral("Live Cut A"),
         {}, -1, QStringLiteral("recording_canon_2")},
        {QStringLiteral("/live-b.flac"), QStringLiteral("Artist B"), QStringLiteral("Live Cut B"),
         {}, -1, QStringLiteral("recording_canon_2")},
        // Unrelated track with its own distinct canonical recording.
        {QStringLiteral("/other.flac"), QStringLiteral("Artist C"), QStringLiteral("Other"),
         {}, -1, QStringLiteral("recording_canon_3")},
    };

    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys(tracks);
    QCOMPARE(keys.value(QStringLiteral("/orig.flac")), QStringLiteral("cg:7"));
    QCOMPARE(keys.value(QStringLiteral("/remaster.flac")), QStringLiteral("cg:7"));
    QCOMPARE(keys.value(QStringLiteral("/live-a.flac")), keys.value(QStringLiteral("/live-b.flac")));
    QVERIFY(keys.value(QStringLiteral("/other.flac")) != keys.value(QStringLiteral("/orig.flac")));
    QVERIFY(keys.value(QStringLiteral("/other.flac")) != keys.value(QStringLiteral("/live-a.flac")));

    QCOMPARE(SongIdentity::pathsConnectedToTrack(tracks, QStringLiteral("/remaster.flac")),
             QStringList({QStringLiteral("/orig.flac"), QStringLiteral("/remaster.flac")}));
    QCOMPARE(SongIdentity::pathsConnectedToTrack(tracks, QStringLiteral("/live-b.flac")),
             QStringList({QStringLiteral("/live-a.flac"), QStringLiteral("/live-b.flac")}));
}

void SongIdentityTest::untaggedTracksStayDistinct()
{
    const QList<SongIdentity::TrackIdentity> tracks{
        {QStringLiteral("/untagged-1.flac"), {}, {}, {}, -1},
        {QStringLiteral("/untagged-2.flac"), QStringLiteral("   "), QStringLiteral("\t"), {}, -1},
        {QStringLiteral("/tagged.flac"), QStringLiteral("Artist"), QStringLiteral("Title"), {}, -1},
    };
    const QHash<QString, QString> keys = SongIdentity::resolvedSongKeys(tracks);
    QVERIFY(keys.value(QStringLiteral("/untagged-1.flac")) != keys.value(QStringLiteral("/untagged-2.flac")));
    QCOMPARE(SongIdentity::pathsConnectedToTrack(tracks, QStringLiteral("/untagged-1.flac")),
             QStringList({QStringLiteral("/untagged-1.flac")}));
    QCOMPARE(SongIdentity::pathsConnectedToTrack(tracks, QStringLiteral("/untagged-2.flac")),
             QStringList({QStringLiteral("/untagged-2.flac")}));
}

QTEST_MAIN(SongIdentityTest)
#include "test_song_identity.moc"
