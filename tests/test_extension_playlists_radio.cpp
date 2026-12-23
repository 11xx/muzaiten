#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

namespace {

QString fixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_PLAYLISTS_RADIO_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../tests/fixtures/extension_playlists_radio_fixture.py"))).canonicalFilePath()
        : override;
}

class HostFixture {
public:
    QTemporaryDir dir;
    ExtensionHost::Paths paths;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.manifestDirs = {dir.filePath(QStringLiteral("manifests")).toStdString()};
        paths.dataRoot = dir.filePath(QStringLiteral("data")).toStdString();
        paths.stateRoot = dir.filePath(QStringLiteral("state")).toStdString();
        paths.cacheRoot = dir.filePath(QStringLiteral("cache")).toStdString();
        paths.outboxPath = dir.filePath(QStringLiteral("extensions.sqlite")).toStdString();
        QDir().mkpath(QString::fromStdString(paths.manifestDirs.front()));
        QDir().mkpath(dir.filePath(QStringLiteral("bin")));
    }

    ~HostFixture()
    {
        if (host) {
            bool done = false;
            host->shutdown(std::chrono::milliseconds(2000), [&](bool) { done = true; });
            [[maybe_unused]] const bool ok = QTest::qWaitFor([&] { return done; }, 3000);
            host.reset();
        }
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            bool flushed = false;
            mirror->flush({}, [&](bool) { flushed = true; });
            [[maybe_unused]] const bool okFlush = QTest::qWaitFor([&] { return flushed; }, 5000);
            bool stopped = false;
            auto stopConn = mirror->stopped.connectScoped([&] { stopped = true; });
            mirror->stop();
            [[maybe_unused]] const bool okStop = QTest::qWaitFor([&] { return stopped; }, 5000);
        }
        settings.reset();
    }

    bool add(const QString &id)
    {
        const QString exe = dir.filePath(QStringLiteral("bin/") + id + QStringLiteral(".py"));
        if (!QFile::copy(fixturePath(), exe)) return false;
        if (!QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), QStringLiteral("Playlists & Radio Fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), exe},
            {QStringLiteral("args"), QJsonArray{QStringLiteral("--id"), id}},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions")}},
            {QStringLiteral("optional_capabilities"), QJsonArray{QStringLiteral("playlists.write"), QStringLiteral("radio")}},
        };
        QFile f(QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + QStringLiteral(".extension.json")));
        if (!f.open(QIODevice::WriteOnly)) return false;
        return f.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact)) > 0;
    }

    bool open()
    {
        settings = std::make_unique<SettingsStore>(dir.filePath(QStringLiteral("state.sqlite")).toStdString());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings);
        return QTest::qWaitFor([&] {
            return muzaiten::native::getBool(
                host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
        }, 5000);
    }
};

} // namespace

class ExtensionPlaylistsRadioTest final : public QObject {
    Q_OBJECT

private slots:
    void playlistsWriteDiffConflictAndFeedback()
    {
        HostFixture fx;
        const std::string extId = "example.pr";
        QVERIFY(fx.add(QString::fromStdString(extId)));
        QVERIFY(fx.open());
        QVERIFY(fx.host->setEnabled(extId, true, false, {"playlists.write", "radio"}));

        // 1. List playlists
        std::optional<Async::Result<ExtensionPlaylistList>> listRes;
        fx.host->listExtensionPlaylists(extId, {}, [&](auto res) { listRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return listRes.has_value(); }, 5000));
        QVERIFY(listRes->ok());
        QCOMPARE(listRes->value->playlists.size(), std::size_t{1});
        QCOMPARE(listRes->value->playlists.front().id, std::string("pl-1"));
        QVERIFY(listRes->value->playlists.front().editable);

        // 2. Read playlist with duplicate entries carrying distinct occurrence keys
        std::optional<Async::Result<ExtensionPlaylistDetail>> readRes;
        fx.host->readExtensionPlaylist(extId, "pl-1", {}, [&](auto res) { readRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return readRes.has_value(); }, 5000));
        QVERIFY(readRes->ok());
        QCOMPARE(readRes->value->revision, std::string("rev-1"));
        QCOMPARE(readRes->value->items.size(), std::size_t{3});
        QCOMPARE(readRes->value->items.at(0).occurrenceKey, std::string("set-1"));
        QCOMPARE(readRes->value->items.at(2).occurrenceKey, std::string("set-3"));

        // 3. Apply diff: add vid-c, move set-3 before set-1, remove set-2
        ExtensionPlaylistDiffOp addOp; addOp.op = "add"; addOp.item = "vid-c";
        ExtensionPlaylistDiffOp moveOp; moveOp.op = "move_before"; moveOp.occurrenceKey = "set-3"; moveOp.beforeOccurrenceKey = "set-1";
        ExtensionPlaylistDiffOp removeOp; removeOp.op = "remove"; removeOp.occurrenceKey = "set-2";
        std::optional<Async::Result<ExtensionPlaylistApplyResult>> applyRes;
        fx.host->applyExtensionPlaylistDiff(extId, "pl-1", "rev-1",
                                            {addOp, moveOp, removeOp}, [&](auto res) { applyRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return applyRes.has_value(); }, 5000));
        QVERIFY(applyRes->ok());
        QCOMPARE(applyRes->value->revision, std::string("rev-2"));
        QCOMPARE(applyRes->value->occurrenceKeys.size(), std::size_t{3});
        QCOMPARE(applyRes->value->occurrenceKeys.at(0).second, std::string("set-3"));
        QCOMPARE(applyRes->value->occurrenceKeys.at(1).second, std::string("set-1"));
        QCOMPARE(applyRes->value->occurrenceKeys.at(2).first, std::string("vid-c"));

        // 4. Stale expected_revision must fail cleanly with revision_conflict
        std::optional<Async::Result<ExtensionPlaylistApplyResult>> conflictRes;
        fx.host->applyExtensionPlaylistDiff(extId, "pl-1", "rev-1",
                                            {addOp}, [&](auto res) { conflictRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return conflictRes.has_value(); }, 5000));
        QVERIFY(!conflictRes->ok());
        QCOMPARE(conflictRes->error.code, QStringLiteral("revision_conflict"));

        // 5. Track feedback
        std::optional<Async::Result<ExtensionTrackFeedbackResult>> fbRes;
        fx.host->sendTrackFeedback(extId, "vid-a", "like", [&](auto res) { fbRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return fbRes.has_value(); }, 5000));
        QVERIFY(fbRes->ok());
        QCOMPARE(fbRes->value->feedback, std::string("like"));
    }

    void radioStartNextTuneAndQueueScreenChipBar()
    {
        HostFixture fx;
        const std::string extId = "example.pr";
        QVERIFY(fx.add(QString::fromStdString(extId)));
        QVERIFY(fx.open());
        QVERIFY(fx.host->setEnabled(extId, true, false, {"playlists.write", "radio"}));

        // 1. Seed radio from local track metadata
        ExtensionRadioSeed seed;
        seed.kind = "track";
        seed.title = "Stargazer";
        seed.artist = "Rainbow";
        seed.durationMs = 506000;
        std::optional<Async::Result<ExtensionRadioPage>> startRes;
        fx.host->startExtensionRadio(extId, seed, {}, [&](auto res) { startRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return startRes.has_value(); }, 5000));
        QVERIFY(startRes->ok());
        QCOMPARE(startRes->value->tracks.size(), std::size_t{2});
        QCOMPARE(startRes->value->chips.size(), std::size_t{3});
        QCOMPARE(startRes->value->nextCursor, std::string("cursor-2"));

        // 2. Paginate continuation via radio.next
        std::optional<Async::Result<ExtensionRadioPage>> nextRes;
        fx.host->nextExtensionRadio(extId, startRes->value->sessionId, startRes->value->nextCursor,
                                    [&](auto res) { nextRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return nextRes.has_value(); }, 5000));
        QVERIFY(nextRes->ok());
        QCOMPARE(nextRes->value->tracks.size(), std::size_t{1});
        QVERIFY(nextRes->value->nextCursor.empty());

        // 3. Retune via radio.tune chip
        std::optional<Async::Result<ExtensionRadioPage>> tuneRes;
        fx.host->tuneExtensionRadio(extId, startRes->value->sessionId, "discover",
                                    [&](auto res) { tuneRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return tuneRes.has_value(); }, 5000));
        QVERIFY(tuneRes->ok());
        QCOMPARE(tuneRes->value->tracks.front().title, std::string("Tuned discover 1"));
        QVERIFY(tuneRes->value->chips.at(2).active);
    }

    void catalogueWireDecodesReleaseDateTrackNumberLikeStatusAndDynamicDetail()
    {
        const QJsonObject trackObj{
            {QStringLiteral("ref"), QJsonObject{{QStringLiteral("service"), QStringLiteral("ytm")},
                                                {QStringLiteral("item"), QStringLiteral("recording")},
                                                {QStringLiteral("key"), QStringLiteral("vid-1")}}},
            {QStringLiteral("subject_kind"), QStringLiteral("recording")},
            {QStringLiteral("listing"), QJsonObject{
                {QStringLiteral("service"), QStringLiteral("ytm")},
                {QStringLiteral("item"), QStringLiteral("recording")},
                {QStringLiteral("key"), QStringLiteral("vid-1")},
                {QStringLiteral("playable"), true},
            }},
            {QStringLiteral("fields"), QJsonObject{
                {QStringLiteral("title"), QStringLiteral("Sebep")},
                {QStringLiteral("released"), QStringLiteral("2024")},
                {QStringLiteral("duration_ms"), 154000},
            }},
            {QStringLiteral("release"), QJsonObject{
                {QStringLiteral("title"), QStringLiteral("Single Album")},
                {QStringLiteral("ref"), QJsonObject{{QStringLiteral("service"), QStringLiteral("ytm")},
                                                    {QStringLiteral("item"), QStringLiteral("release")},
                                                    {QStringLiteral("key"), QStringLiteral("MPREb_1")}}},
            }},
            {QStringLiteral("track_number"), 4},
            {QStringLiteral("disc_number"), 2},
            {QStringLiteral("like_status"), QStringLiteral("like")},
        };
        const QJsonObject reply{
            {QStringLiteral("item"), QJsonObject{
                {QStringLiteral("ref"), QJsonObject{{QStringLiteral("service"), QStringLiteral("ytm")},
                                                    {QStringLiteral("item"), QStringLiteral("playlist")},
                                                    {QStringLiteral("key"), QStringLiteral("RDAMVM1")}}},
                {QStringLiteral("subject_kind"), QStringLiteral("playlist")},
                {QStringLiteral("fields"), QJsonObject{{QStringLiteral("title"), QStringLiteral("My Mix")}}},
            }},
            {QStringLiteral("items"), QJsonArray{trackObj}},
            {QStringLiteral("is_dynamic"), true},
        };
        const ExtensionCatalogue::Detail query{
            {"ytm", "playlist", "RDAMVM1"},
            ExtensionCatalogue::SubjectKind::Playlist,
            {},
            50,
        };
        const QByteArray raw = QJsonDocument(reply).toJson(QJsonDocument::Compact);
        const auto decoded = ExtensionCatalogue::Wire::decode(
            muzaiten::native::parseJson(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size()))).value(), query);
        QVERIFY(decoded.has_value());
        QVERIFY(decoded->detailDynamic);
        QCOMPARE(decoded->detailItems.size(), std::size_t{1});
        const auto &item = decoded->detailItems.front();
        QVERIFY(item.release.has_value());
        QCOMPARE(item.release->title, std::string("Single Album"));
        QCOMPARE(item.trackNumber.value_or(0), 4);
        QCOMPARE(item.discNumber.value_or(0), 2);
        QCOMPARE(item.playability(), ExtensionCatalogue::Playability::Playable);
        QCOMPARE(item.likeStatus, std::string("like"));
        const auto *released = std::get_if<std::string>(&item.fields.released);
        QVERIFY(released != nullptr);
        QCOMPARE(*released, std::string("2024"));
    }
};

QTEST_MAIN(ExtensionPlaylistsRadioTest)
#include "test_extension_playlists_radio.moc"
