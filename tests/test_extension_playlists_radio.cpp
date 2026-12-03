#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionHost.h"
#include "ui/QueueScreen.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPushButton>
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
        paths.manifestDirs = {dir.filePath(QStringLiteral("manifests"))};
        paths.dataRoot = dir.filePath(QStringLiteral("data"));
        paths.stateRoot = dir.filePath(QStringLiteral("state"));
        paths.cacheRoot = dir.filePath(QStringLiteral("cache"));
        paths.outboxPath = dir.filePath(QStringLiteral("extensions.sqlite"));
        QDir().mkpath(paths.manifestDirs.first());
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
            mirror->flush(QCoreApplication::instance(), [&](bool) { flushed = true; });
            [[maybe_unused]] const bool okFlush = QTest::qWaitFor([&] { return flushed; }, 5000);
            bool stopped = false;
            QObject::connect(mirror.get(), &SettingsMirror::stopped, QCoreApplication::instance(), [&] { stopped = true; });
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
        QFile f(QDir(paths.manifestDirs.first()).filePath(id + QStringLiteral(".extension.json")));
        if (!f.open(QIODevice::WriteOnly)) return false;
        return f.write(QJsonDocument(manifest).toJson(QJsonDocument::Compact)) > 0;
    }

    bool open()
    {
        settings = std::make_unique<SettingsStore>(dir.filePath(QStringLiteral("state.sqlite")));
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings);
        return QTest::qWaitFor([&] {
            return host->handleIpc(QStringLiteral("extensions-status"), {}).value(QStringLiteral("storage_ready")).toBool();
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
        const QString extId = QStringLiteral("example.pr");
        QVERIFY(fx.add(extId));
        QVERIFY(fx.open());
        QVERIFY(fx.host->setEnabled(extId, true, false, {QStringLiteral("playlists.write"), QStringLiteral("radio")}));

        // 1. List playlists
        std::optional<Async::Result<ExtensionPlaylistList>> listRes;
        fx.host->listExtensionPlaylists(extId, {}, [&](auto res) { listRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return listRes.has_value(); }, 5000));
        QVERIFY(listRes->ok());
        QCOMPARE(listRes->value->playlists.size(), 1);
        QCOMPARE(listRes->value->playlists.first().id, QStringLiteral("pl-1"));
        QVERIFY(listRes->value->playlists.first().editable);

        // 2. Read playlist with duplicate entries carrying distinct occurrence keys
        std::optional<Async::Result<ExtensionPlaylistDetail>> readRes;
        fx.host->readExtensionPlaylist(extId, QStringLiteral("pl-1"), {}, [&](auto res) { readRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return readRes.has_value(); }, 5000));
        QVERIFY(readRes->ok());
        QCOMPARE(readRes->value->revision, QStringLiteral("rev-1"));
        QCOMPARE(readRes->value->items.size(), 3);
        QCOMPARE(readRes->value->items.at(0).occurrenceKey, QStringLiteral("set-1"));
        QCOMPARE(readRes->value->items.at(2).occurrenceKey, QStringLiteral("set-3"));

        // 3. Apply diff: add vid-c, move set-3 before set-1, remove set-2
        ExtensionPlaylistDiffOp addOp; addOp.op = QStringLiteral("add"); addOp.item = QStringLiteral("vid-c");
        ExtensionPlaylistDiffOp moveOp; moveOp.op = QStringLiteral("move_before"); moveOp.occurrenceKey = QStringLiteral("set-3"); moveOp.beforeOccurrenceKey = QStringLiteral("set-1");
        ExtensionPlaylistDiffOp removeOp; removeOp.op = QStringLiteral("remove"); removeOp.occurrenceKey = QStringLiteral("set-2");
        std::optional<Async::Result<ExtensionPlaylistApplyResult>> applyRes;
        fx.host->applyExtensionPlaylistDiff(extId, QStringLiteral("pl-1"), QStringLiteral("rev-1"),
                                            {addOp, moveOp, removeOp}, [&](auto res) { applyRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return applyRes.has_value(); }, 5000));
        QVERIFY(applyRes->ok());
        QCOMPARE(applyRes->value->revision, QStringLiteral("rev-2"));
        QCOMPARE(applyRes->value->occurrenceKeys.size(), 3);
        QCOMPARE(applyRes->value->occurrenceKeys.at(0).second, QStringLiteral("set-3"));
        QCOMPARE(applyRes->value->occurrenceKeys.at(1).second, QStringLiteral("set-1"));
        QCOMPARE(applyRes->value->occurrenceKeys.at(2).first, QStringLiteral("vid-c"));

        // 4. Stale expected_revision must fail cleanly with revision_conflict
        std::optional<Async::Result<ExtensionPlaylistApplyResult>> conflictRes;
        fx.host->applyExtensionPlaylistDiff(extId, QStringLiteral("pl-1"), QStringLiteral("rev-1"),
                                            {addOp}, [&](auto res) { conflictRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return conflictRes.has_value(); }, 5000));
        QVERIFY(!conflictRes->ok());
        QCOMPARE(conflictRes->error.code, QStringLiteral("revision_conflict"));

        // 5. Track feedback
        std::optional<Async::Result<ExtensionTrackFeedbackResult>> fbRes;
        fx.host->sendTrackFeedback(extId, QStringLiteral("vid-a"), QStringLiteral("like"), [&](auto res) { fbRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return fbRes.has_value(); }, 5000));
        QVERIFY(fbRes->ok());
        QCOMPARE(fbRes->value->feedback, QStringLiteral("like"));
    }

    void radioStartNextTuneAndQueueScreenChipBar()
    {
        HostFixture fx;
        const QString extId = QStringLiteral("example.pr");
        QVERIFY(fx.add(extId));
        QVERIFY(fx.open());
        QVERIFY(fx.host->setEnabled(extId, true, false, {QStringLiteral("playlists.write"), QStringLiteral("radio")}));

        // 1. Seed radio from local track metadata
        ExtensionRadioSeed seed;
        seed.kind = QStringLiteral("track");
        seed.title = QStringLiteral("Stargazer");
        seed.artist = QStringLiteral("Rainbow");
        seed.durationMs = 506000;
        std::optional<Async::Result<ExtensionRadioPage>> startRes;
        fx.host->startExtensionRadio(extId, seed, {}, [&](auto res) { startRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return startRes.has_value(); }, 5000));
        QVERIFY(startRes->ok());
        QCOMPARE(startRes->value->tracks.size(), 2);
        QCOMPARE(startRes->value->chips.size(), 3);
        QCOMPARE(startRes->value->nextCursor, QStringLiteral("cursor-2"));

        // 2. Paginate continuation via radio.next
        std::optional<Async::Result<ExtensionRadioPage>> nextRes;
        fx.host->nextExtensionRadio(extId, startRes->value->sessionId, startRes->value->nextCursor,
                                    [&](auto res) { nextRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return nextRes.has_value(); }, 5000));
        QVERIFY(nextRes->ok());
        QCOMPARE(nextRes->value->tracks.size(), 1);
        QVERIFY(nextRes->value->nextCursor.isEmpty());

        // 3. Retune via radio.tune chip
        std::optional<Async::Result<ExtensionRadioPage>> tuneRes;
        fx.host->tuneExtensionRadio(extId, startRes->value->sessionId, QStringLiteral("discover"),
                                    [&](auto res) { tuneRes = std::move(res); });
        QVERIFY(QTest::qWaitFor([&] { return tuneRes.has_value(); }, 5000));
        QVERIFY(tuneRes->ok());
        QCOMPARE(tuneRes->value->tracks.first().title, QStringLiteral("Tuned discover 1"));
        QVERIFY(tuneRes->value->chips.at(2).active);

        // 4. Verify QueueScreen inline radio tuner chip bar renders & emits chip click
        QueueScreen screen;
        screen.setExtensionRadioState(true, tuneRes->value->title, tuneRes->value->chips, true);
        auto *bar = screen.findChild<QWidget *>(QStringLiteral("QueueExtensionRadioBar"));
        QVERIFY(bar != nullptr);
        QVERIFY(!bar->isHidden());

        QSignalSpy chipSpy(&screen, &QueueScreen::extensionRadioChipSelected);
        QPushButton *familiarBtn = nullptr;
        for (auto *btn : bar->findChildren<QPushButton *>()) {
            if (btn->property("radioChipId").toString() == QStringLiteral("familiar")) {
                familiarBtn = btn;
                break;
            }
        }
        QVERIFY(familiarBtn != nullptr);
        familiarBtn->click();
        QCOMPARE(chipSpy.count(), 1);
        QCOMPARE(chipSpy.first().first().toString(), QStringLiteral("familiar"));

        // 5. Verify QueueScreen bottom Load More footer button emits loadMoreRequested
        screen.setLoadMoreState(true, false);
        QSignalSpy loadMoreSpy(&screen, &QueueScreen::loadMoreRequested);
        auto *loadBtn = screen.findChild<QPushButton *>(QStringLiteral("QueueLoadMoreButton"));
        QVERIFY(loadBtn != nullptr);
        QVERIFY(!loadBtn->isHidden());
        loadBtn->click();
        QCOMPARE(loadMoreSpy.count(), 1);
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
            {QStringLiteral("ytm"), QStringLiteral("playlist"), QStringLiteral("RDAMVM1")},
            ExtensionCatalogue::SubjectKind::Playlist,
            {},
            50,
        };
        const auto decoded = ExtensionCatalogue::Wire::decode(reply, query);
        QVERIFY(decoded.has_value());
        QVERIFY(decoded->detailDynamic);
        QCOMPARE(decoded->detailItems.size(), 1);
        const auto &item = decoded->detailItems.first();
        QVERIFY(item.release.has_value());
        QCOMPARE(item.release->title, QStringLiteral("Single Album"));
        QCOMPARE(item.trackNumber.value_or(0), 4);
        QCOMPARE(item.discNumber.value_or(0), 2);
        QCOMPARE(item.playability(), ExtensionCatalogue::Playability::Playable);
        QCOMPARE(item.likeStatus, QStringLiteral("like"));
        const auto *released = std::get_if<QString>(&item.fields.released);
        QVERIFY(released != nullptr);
        QCOMPARE(*released, QStringLiteral("2024"));
    }
};

QTEST_MAIN(ExtensionPlaylistsRadioTest)
#include "test_extension_playlists_radio.moc"
